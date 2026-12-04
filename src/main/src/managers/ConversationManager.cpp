/**
 * ConversationManager.cpp — Normal AI conversation (Slices 1+2).
 *
 * Slice 1 (shipped, hardware-verified): device-side FSM on its own task —
 *
 *   STT result (no media/control match, previously ignored)
 *     → handleUtterance()           [mic task, non-blocking hand-off]
 *     → THINKING (own task)         [display + work, BOOT cancels]
 *     → RESPONDING                  [response presented]
 *     → IDLE                        [idle screen restored]
 *
 * Slice 2: the THINKING phase now runs the REAL pipeline, all on the
 * conversation task:
 *
 *   text → callLlm()            OpenAI chat completions, direct HTTPS with
 *                               the dashboard-configured key (device already
 *               ↓               holds it via /device/ai-config; mirrors
 *               ↓               AiMediaMatcher::directLlmChat).
 *       answer text
 *               ↓
 *   text → synthesizeSpeechDirect()
 *                               OpenAI /v1/audio/speech, direct HTTPS
 *               ↓               (approved: LAN bridge not deployed).
 *       /sdcard/tts/answer.wav
 *               ↓
 *   RESPONDING: AudioManager::playFile (the EXISTING pipeline — Playback-
 *   Started/Ended events, stop(), volume, I²S all behave as for media),
 *   turn waits for playback to finish, then restores the idle screen.
 *
 * Failure policy: LLM or TTS failure → fixed spoken apology + return to
 * idle. The device never hangs: every network call is timeout-bounded and
 * BOOT cancel always wins (playback cancel stops audio immediately).
 *
 * STILL deliberately untouched: VoiceState, PlaybackState internals, media
 * matching, pairing, scheduler, existing STT/TTS code paths.
 */
#include "ConversationManager.h"
#include "src/config/defaults.h"
#include "src/utils/logger.h"
#include "src/mcp/McpServer.h"
#include "WebApiClient.h"
#include "src/utils/json_utils.h"
#include "DisplayManager.h"
#include "AudioManager.h"
#include "SpeechManager.h"
#include "SDManager.h"
#include "ConfigManager.h"
#include "SettingsManager.h"  // per-device assistant name/role/language (prompt builder)

#include <ArduinoJson.h>

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <HTTPClient.h>
#include <WiFiClient.h>
#include <WiFiClientSecure.h>
#include <SD_MMC.h>
#include <driver/i2s.h>  // i2s_zero_dma_buffer (Groq cancel path)
#include "src/config/pins.h"  // I2S_SPEAKER_PORT (Groq cancel path)
#include <memory>
#include "src/assets/gts_root_r4.h"

// ─── Slice-2 pipeline tunables ───────────────────────────────────────────────

// LLM answer ceiling. Keep this bounded for child-safe spoken answers while
// avoiding the earlier 150-token ceiling truncating longer valid responses.
// See defaults.h GROQ_LLM_MAX_TOKENS: reasoning tokens come out of the same
// budget — a small cap produced mid-sentence truncations (finish_reason="length").
static const int LLM_MAX_TOKENS = 4096;

// Network timeouts. The LLM call can take a few seconds; TTS synthesis
// typically 1–3 s for short answers. Both bounded so a hung TLS connection
// can never stall the conversation task forever.
static const uint32_t LLM_TIMEOUT_MS = 20000;
static const uint32_t TTS_TIMEOUT_MS = 20000;

// OpenAI TTS voice (alloy = neutral, kid-friendly).
static const char *TTS_VOICE = "alloy";

// OpenAI TTS model. Must be a speech model — "gpt-4o-mini" (the chat model)
// is NOT valid on /v1/audio/speech; tts-1 is the stable classic TTS model.
static const char *TTS_MODEL = "tts-1";

// TTS requests: up to 2 attempts. Field testing showed an occasional HTTP 431
// "Request Header Fields Too Large" with an HTML body — not OpenAI's normal
// JSON errors, and the same small header block succeeds on /v1/chat/
// completions and the STT endpoints seconds earlier, so this reads like a
// flaky middlebox/edge hiccup rather than our request shape. One quick retry
// covers it; a persistent 431 means the network path itself is filtering.
static const int TTS_MAX_ATTEMPTS = 2;

// Minimum plausible WAV size (bytes): header + a fraction of a second of
// audio. Smaller files mean the synthesis actually failed.
static const size_t TTS_MIN_WAV_BYTES = 1000;

// Download stall guard. If a streaming response body produces no bytes for
// this long, the connection is considered dead even while the TCP link still
// LOOKS connected (e.g. chunked responses with keep-alive, where the loop can
// otherwise poll available()==0 forever after the body is done — observed as
// a silent THINKING hang in the field). Generous: normal TTS streams are
// continuous; only a truly stalled connection trips this.
static const uint32_t TTS_STALL_TIMEOUT_MS = 8000;

// Spoken-language table for the LLM directive (dashboard Spoken Language
// codes → name + script note). Guides only the TEXT the model produces —
// STT/TTS providers, models and settings stay untouched; note the Orpheus
// English voice cannot SYNTHESIZE most of these languages (English + Arabic
// models only), which is reported to the parent in the dashboard.
struct AiLanguageInfo { const char *code; const char *name; const char *note; };
static const AiLanguageInfo AI_LANGUAGES[] = {
  {"en", "English",  "English script"},
  {"hi", "Hindi",    "Devanagari script"},
  {"ur", "Urdu",     "Arabic script"},
  {"bn", "Bengali",  "Bengali script"},
  {"ta", "Tamil",    "Tamil script"},
  {"te", "Telugu",   "Telugu script"},
  {"mr", "Marathi",  "Devanagari script"},
  {"gu", "Gujarati", "Gujarati script"},
  {"pa", "Punjabi",  "Gurmukhi script"},
  {"kn", "Kannada",  "Kannada script"},
  {"ml", "Malayalam", "Malayalam script"},
  {"es", "Spanish",  "Latin script"},
  {"fr", "French",   "Latin script"},
  {"ar", "Arabic",   "Arabic script"},
};

// Language directive for the system prompt. English keeps its original
// wording ("Answer in English only."); every other saved language asks for
// that language in its proper script. Unknown/cleared codes fall back to
// English (never crash on a partial settings payload).
static String languageInstruction() {
  const String lang = SettingsManager::getLanguage();
  for (const AiLanguageInfo &l : AI_LANGUAGES) {
    if (lang == l.code) {
      if (String(l.code) == "en") return String(" Answer in English only.");
      return String(" Respond in ") + l.name + " — use " + l.name +
             " words written in the " + l.note + ".";
    }
  }
  return String(" Answer in English only.");
}

// Behavioral rules shared by every assistant configuration — unchanged
// wording from the previous compiled default prompt.
static const char *LLM_PROMPT_RULES =
  " Keep answers VERY short: 1-3 short "
  "sentences, simple words, spoken style (the answer is read aloud and shown "
  "on a tiny screen). Never use lists, markdown or emojis. Be playful, "
  "encouraging and safe: if asked something not suitable for a child, give a "
  "gentle age-appropriate answer instead. If the child asks to play a song "
  "or story, tell them to press the button and say 'play' and its name.";

// Per-device assistant customization (dashboard → AI Assistant Settings →
// heartbeat → NVS → prompt). Composed per turn so a saved name/role/language
// takes effect without a reflash and is re-applied after every reboot.
// • name: how the AI introduces itself (empty → compiled default).
// • role: free-form personality text injected by the EXISTING prompt mechanism
//   (no new settings framework; empty → compiled default personality).
// • language: guides the LLM's spoken language only — the STT model/language
//   and TTS voice/model are intentionally untouched per provider constraints.
// Both LLM paths (direct groq chat and MCP/tool-calling conversations) use
// this builder, so the identity stays consistent across modes.
static String buildSystemPrompt() {
  String name = SettingsManager::getAssistantName();
  if (name.length() == 0) name = DEFAULT_ASSISTANT_NAME;
  String role = SettingsManager::getAssistantRole();

  String p = "You are ";
  p += name;
  p += ", a warm and friendly learning companion for young children (ages 3-10).";
  if (role.length() > 0) {
    p += " Your role and personality: ";
    p += role;
  }
  p += languageInstruction();
  p += LLM_PROMPT_RULES;
  return p;
}

// Fixed spoken apology when the pipeline fails (matches the display text).
static const char *PIPELINE_FAIL_RESPONSE =
  "Sorry, my thinking brain could not reach the internet just now. "
  "Please try again in a little while!";

// Natural goodbye spoken when the follow-up listening window expires with
// no speech (Slice 3). Translations cover the dashboard language list; any
// unknown/cleared code falls back to English (same fallback policy as
// languageInstruction()). Mirrors the LLM language directive's contract:
// this text reaches the SAME configured TTS pipeline, so languages the
// configured voice cannot synthesize degrade exactly like a model answer
// would — never a new failure mode.
static String followUpGoodbyeText() {
  struct GoodbyeInfo { const char *code; const char *text; };
  static const GoodbyeInfo GOODBYES[] = {
    {"en", "I don't think you have any more questions. Goodbye!"},
    {"hi", "अब शायद आपके और कोई सवाल नहीं हैं। बाय बाय!"},
    {"ur", "اب شاید آپ کے مزید کوئی سوالات نہیں ہیں۔ خداحافظ!"},
    {"bn", "মনে হচ্ছে এখন আপনার আর কোনো প্রশ্ন নেই। বিদায়!"},
    {"ta", "இனி கேள்விகள் இல்லை என்று நினைக்கிறேன். வணக்கம்!"},
    {"te", "ఇప్పుడు మరిన్ని ప్రశ్నలు లేవని అనిపిస్తోంది. వీడ్కోలు!"},
    {"mr", "असं वाटतंय की आता आणखी प्रश्न नाहीत. अलविदा!"},
    {"gu", "લાગે છે કે હવે બીજા કોઈ પ્રશ્નો નથી. વિદાય!"},
    {"pa", "ਜਾਪਦਾ ਹੈ ਕਿ ਹੁਣ ਹੋਰ ਸਵਾਲ ਨਹੀਂ ਹਨ। ਵਿਦਾਇ!"},
    {"kn", "ಇನ್ನು ಯಾವುದೇ ಪ್ರಶ್ನೆಗಳಿಲ್ಲ ಎಂದು ತೋರುತ್ತಿದೆ. ವಿದಾಯ!"},
    {"ml", "ഇനി ചോദ്യങ്ങളില്ലെന്നു തോന്നുന്നു. വിട!"},
    {"es", "Creo que ya no tienes más preguntas. ¡Adiós!"},
    {"fr", "Je crois que tu n'as plus de questions. Au revoir !"},
    {"ar", "لا أظن أن لديك أسئلة أخرى. مع السلامة!"},
  };
  const String lang = SettingsManager::getLanguage();
  for (const GoodbyeInfo &g : GOODBYES) {
    if (lang == g.code) return String(g.text);
  }
  return String(GOODBYES[0].text);
}

// One-line preview of the spoken answer. Correlates the answer TEXT with the
// audio the TTS actually delivers: a response stream can end cleanly
// ("end-of-body") and still carry far less audio than the text needs — heard
// as "the reply stops mid-sentence" even though nothing was truncated on the
// wire. Only the model's own answer is logged (never keys/tokens); newlines
// are flattened so one turn stays one log record.
static volatile uint32_t s_activeSessionId = 0;

static void logAnswerPreview(const String &answer) {
  String preview = answer.substring(0, 60);
  preview.replace('\n', ' ');
  preview.replace('\r', ' ');
  preview.replace('\t', ' ');
  LOG_I(LOG_TAG_CONV, "Answer (%u chars): %s%s",
        (unsigned)answer.length(), preview.c_str(),
        answer.length() > preview.length() ? "..." : "");
}

static void logLlmFinishReason(const String &response, uint32_t sessionId) {
  JsonDocument doc;
  DeserializationError error = deserializeJson(doc, response);
  const char *reason = error ? "unavailable" :
      (doc["choices"][0]["finish_reason"] | "unknown");
  LOG_I(LOG_TAG_CONV, "[%lu] LLM finish_reason=%s",
        (unsigned long)sessionId, reason);
}

// Clean up a token-limited (finish_reason="length") generation so the TTS
// input never audibly stops MID-sentence: when the text does not already end
// with sentence punctuation, clip it back to the last complete sentence.
// Returns the possibly-clipped text; callers log what was removed.
static String clipToCompleteSentence(const String &in) {
  static const char *const kTerminators[] = {".", "!", "?", "।", "؟", "。", "！", "？"};
  const size_t len = in.length();
  if (len == 0) return in;
  for (const char *t : kTerminators) {
    const size_t tLen = strlen(t);
    if (len >= tLen && memcmp(in.c_str() + len - tLen, t, tLen) == 0) {
      return in;  // already ends with a complete sentence
    }
  }
  int lastEnd = -1;
  for (const char *t : kTerminators) {
    int at = in.lastIndexOf(t);
    if (at > lastEnd) lastEnd = at;
  }
  if (lastEnd < 0 || lastEnd < 10) return in;  // too little content to clip — keep and report
  String clipped = in.substring(0, lastEnd + 1);
  clipped.trim();
  return clipped;
}

// Apply the clip only for a genuinely token-limited generation, with one
// explicit log line carrying the session ID (finish_reason="length").
static String handleLLMCompletionLimit(const String &answer, const char *finishReason, uint32_t sessionId) {
  if (finishReason == nullptr || strcmp(finishReason, "length") != 0) return answer;
  LOG_W(LOG_TAG_CONV, "[%lu] LLM answer clipped by the provider token limit — keeping complete sentences only",
        (unsigned long)sessionId);
  const String clipped = clipToCompleteSentence(answer);
  if (clipped.length() < answer.length()) {
    LOG_I(LOG_TAG_CONV, "[%lu] LLM clipped trailing incomplete sentence: %u chars removed (kept %u)",
          (unsigned long)sessionId,
          (unsigned)(answer.length() - clipped.length()), (unsigned)clipped.length());
  }
  return clipped;
}

// ─── MCP custom-hardware tools (stage 1) ─────────────────────────────────────
// When McpServer holds at least one tool, each conversation turn asks the LLM
// with a "tools" array (OpenAI/Groq function-calling wire format — the same
// JSON-RPC shape the ESP-IDF MCP reference produces). The model either
// answers directly (ordinary chat) or emits one tool_calls entry; we execute
// the named tool locally via McpServer::invokeTool() and send a SECOND
// chat-completions round with role:"tool" to turn the result into a spoken
// sentence. Two bounded round-trips max — no streaming, no extra transport.
static const int MCP_MAX_TOOL_ROUNDS = 2;   // LLM round-trips per turn
// Tool-dialect rules ONLY — the assistant identity, role/personality and
// spoken language come from buildSystemPrompt() so the per-device dashboard
// settings (name / role / Hindi-English) apply identically to tool-calling
// turns. The old constant here duplicated "You are Nonu … Answer in
// English only." which silently overrode the saved assistant settings on
// every MCP/tool round — that duplication is the bug being fixed.
static const char *MCP_TOOL_RULES =
  "Some tools are connected to real hardware on this device. When the child "
  "asks to change or check something a tool can do, CALL that tool instead "
  "of just talking about it. Never invent a tool that is not in the list. "
  "After a tool runs, announce the result in one short spoken sentence. "
  "Some tools belong to OTHER devices or rooms — each tool's description "
  "says which device it controls (for example [Device: Kids Room RGB]). "
  "When the child asks about another device or room BY NAME, call the tool "
  "whose device matches their words, and do NOT use this device's own "
  "hardware tools for those requests. When the child asks to change ALL the "
  "lights, or names several lights at once (for example 'turn all the lights "
  "pink' or 'green light here and pink in Kids'), make ONE tool call for "
  "EACH light: this device's own tool first (self.rgb.*), then the other "
  "device's tool. Both calls in the same turn are correct and expected.";

// ─── Static members ────────────────────────────────────────────────────────
volatile ConversationState ConversationManager::s_state = ConversationState::IDLE;
TaskHandle_t ConversationManager::s_taskHandle = nullptr;
QueueHandle_t ConversationManager::s_turnQueue = nullptr;
volatile bool ConversationManager::s_cancelRequested = false;
String ConversationManager::s_history = "";
static volatile unsigned long s_utteranceFinalizedMs = 0;
// Follow-up conversation end requests (Slice 3). Both are latched from the
// mic task and drained ONLY on the conversation task, so the String history
// and the FSM are never touched cross-task. s_goodbyeRequest → speak the
// natural goodbye + reset history; s_clearHistoryRequest → reset history
// silently (voice-exit phrase).
static volatile bool s_goodbyeRequested = false;
static volatile bool s_clearHistoryRequested = false;

void ConversationManager::setUtteranceFinalizedMs(unsigned long timestampMs) {
  s_utteranceFinalizedMs = timestampMs;
}

// ─── External-integration tools cache (dashboard-registered devices) ────────
// The owner user's external tools (e.g. rgb_set_color on a "Kids" room
// ESP32), refreshed by the conversation loop at most once per TTL. Global
// (file-level) because BOTH the OpenAI and Groq turn paths use it, and the
// runTurn/ runGroqTurn gates read it long before callLlmWithTools.
static const unsigned long REMOTE_TOOLS_TTL_MS = 5UL * 60UL * 1000UL;
static String s_remoteToolsJson = "";
static unsigned long s_remoteToolsFetchedMs = 0;

// ─── JSON escape (mirrors AiMediaMatcher) ────────────────────────────────────

static String jsonEscape(const String &s) {
  String out;
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '"' || c == '\\') { out += '\\'; out += c; }
    else if ((unsigned char)c >= 0x20) out += c;  // drop control chars; UTF-8 passes through
  }
  return out;
}

// ─── Initialization ──────────────────────────────────────────────────────────

bool ConversationManager::begin() {
  if (s_taskHandle != nullptr) {
    LOG_W(LOG_TAG_CONV, "begin() called twice — ignoring");
    return true;
  }

  s_state = ConversationState::IDLE;
  s_cancelRequested = false;
  s_history = "";

  // Turn queue: depth 1, item = heap String handle. The newest request wins
  // so a child who keeps talking always gets the latest request processed
  // and stale ones are dropped, never accumulated.
  s_turnQueue = xQueueCreate(1, sizeof(String *));
  if (s_turnQueue == nullptr) {
    LOG_E(LOG_TAG_CONV, "Turn queue creation failed");
    return false;
  }

  // Clear any stale TTS answer left behind by a reboot/reflash mid-synthesis
  // (the file is created the moment OpenAI responds, so an interrupted turn
  // can strand a 0-byte WAV). It is always rewritten per turn, so deleting
  // it at boot loses nothing and keeps the SD card clean.
  if (SDManager::isMounted() && SDManager::exists("/sdcard/tts/answer.wav")) {
    if (SDManager::remove("/sdcard/tts/answer.wav")) {
      LOG_I(LOG_TAG_CONV, "Removed stale TTS answer file");
    }
  }

  xTaskCreatePinnedToCore(
    taskLoop,
    "conversation",
    TASK_CONVERSATION_STACK,
    nullptr,
    TASK_CONVERSATION_PRIORITY,
    &s_taskHandle,
    TASK_CONVERSATION_CORE
  );
  LOG_I(LOG_TAG_CONV, "Conversation task started (stack=%d, core=%d, mode=llm+tts)",
    TASK_CONVERSATION_STACK, TASK_CONVERSATION_CORE);
  return true;
}

// ─── State queries ───────────────────────────────────────────────────────────

bool ConversationManager::isActive() {
  ConversationState st = s_state;
  return st == ConversationState::THINKING || st == ConversationState::RESPONDING;
}

ConversationState ConversationManager::getState() {
  return s_state;
}

bool ConversationManager::isThinking() {
  return s_state == ConversationState::THINKING;
}

// ─── Entry point (called from the voice-intent router, mic task) ─────────────

void ConversationManager::handleUtterance(const String &text) {
  String trimmed = text;
  trimmed.trim();
  if (trimmed.length() == 0) {
    LOG_D(LOG_TAG_CONV, "Empty utterance — ignoring");
    return;
  }

  // A turn already in flight: this press cannot interrupt THINKING (that is
  // BOOT-cancel's job) and starting a second pipeline run would fight the
  // first one over the display and audio. Drop the new request; the FSM
  // returns to IDLE quickly and the child can retry.
  if (isActive()) {
    LOG_I(LOG_TAG_CONV, "Turn already active (state=%d) — dropping new utterance",
          (int)s_state);
    return;
  }

  LOG_I(LOG_TAG_CONV, "Conversation request: '%s'", trimmed.c_str());

  // Hand off to the conversation task. The String is heap-allocated and
  // ownership passes to the task (freed there after processing). Drain any
  // stale queued payload first (depth-1 queue) so a queued-but-unconsumed
  // allocation can never leak.
  String *stale = nullptr;
  if (xQueueReceive(s_turnQueue, &stale, 0) == pdTRUE && stale != nullptr) {
    delete stale;
    LOG_D(LOG_TAG_CONV, "Dropped stale queued utterance");
  }
  String *payload = new String(trimmed);
  if (payload == nullptr) {
    LOG_E(LOG_TAG_CONV, "Out of memory queueing utterance");
    return;
  }
  if (xQueueSend(s_turnQueue, &payload, 0) != pdTRUE) {
    delete payload;
    LOG_E(LOG_TAG_CONV, "Failed to queue utterance");
  }
}

// ─── Cancel (BOOT press; any task) ───────────────────────────────────────────

void ConversationManager::cancel() {
  if (s_state == ConversationState::IDLE) return;

  LOG_I(LOG_TAG_CONV, "[%lu] Cancel requested (state=%d)",
        (unsigned long)s_activeSessionId, (int)s_state);
  s_cancelRequested = true;

  if (s_state == ConversationState::RESPONDING && isGroqProvider()) {
    // Groq RESPONDING streams PCM from the conversation task through
    // AudioManager::writePcm — NOT a file in the AudioManager pipeline.
    // AudioManager invalidates the stream generation; its owner exits after
    // the bounded write/drain step and releases its output reservation.
    AudioManager::cancelConnectionChime();
    AudioManager::cancelVoicePrompt();
    AudioManager::stop();
    s_state = ConversationState::IDLE;
    DisplayManager::returnToIdle();
    return;
  }

  if (s_state == ConversationState::RESPONDING) {
    // RESPONDING means the TTS WAV is playing through the standard pipeline:
    // AudioManager::stop() halts playback (publishes PlaybackStopped) and the
    // turn loop below observes the resulting IDLE state and exits without
    // touching the display again (the mic task already restored idle).
    AudioManager::stop();
  }
  // Restore the home screen now for every cancelable phase, THINKING included,
  // so the press is answered immediately. A THINKING turn may still be inside
  // an HTTP call; it exits silently when that returns, because every late
  // display or state write in the turn checks s_cancelRequested first.
  s_state = ConversationState::IDLE;
  DisplayManager::returnToIdle();
}

// ─── Conversation task ───────────────────────────────────────────────────────

void ConversationManager::taskLoop(void *params) {
  (void)params;
  while (true) {
    // Slice 3: drain the follow-up end requests (goodbye + explicit end) on
    // the SAME task that owns s_history and the FSM — the latches are set
    // from the mic task but the String history and FSM are never touched
    // cross-task. The queue wait is bounded (250 ms) so they are polled
    // while the device sits idle.
    if (s_goodbyeRequested) {
      s_goodbyeRequested = false;
      runGoodbyeTurn();
      // The goodbye is also a conversation end: a turn queued before the
      // window expired (STT raced the expiry) is now stale — drop it.
      String *stale = nullptr;
      while (xQueueReceive(s_turnQueue, &stale, 0) == pdTRUE && stale != nullptr) {
        delete stale;
        LOG_D(LOG_TAG_CONV, "Dropped utterance queued behind the goodbye");
      }
      continue;
    }
    if (s_clearHistoryRequested && s_state == ConversationState::IDLE) {
      s_clearHistoryRequested = false;
      s_history = "";
      LOG_I(LOG_TAG_CONV, "Conversation history cleared (explicit end)");
    }
    String *payload = nullptr;
    if (xQueueReceive(s_turnQueue, &payload, pdMS_TO_TICKS(250)) == pdTRUE &&
        payload != nullptr) {
      String text = *payload;
      delete payload;
      runTurn(text);
    }
  }
}

// ─── Follow-up window expiry (Slice 3) ─────────────────────────────────────
// Called on the MIC task when SpeechManager discarded the no-speech follow-up
// capture. Only latches; the conversation task does all the work.
void ConversationManager::onFollowUpWindowExpired() {
  s_goodbyeRequested = true;
  LOG_I(LOG_TAG_CONV, "Follow-up window expired with no speech — goodbye queued");
}

void ConversationManager::endConversation() {
  cancel();  // no-op when idle; restores idle + cancels an in-flight turn
  s_clearHistoryRequested = true;
}

// ─── User farewell turn (Req 1) ────────────────────────────────────────
// Explicit farewell from the USER ("thank you, bye", "see you later", ...).
// Reuses the follow-up-expiry goodbye machinery end-to-end: ON LATCH only —
// the conversation task does all the work (it owns s_history and the FSM).
// The goodbye turn speaks ONE short natural farewell through the configured
// TTS pipeline (fully played, natural end/cancel — never a fixed delay),
// clears the conversation history, returns to idle, and never re-arms a
// follow-up window, so the goodbye can never loop and no new listening
// cycle starts: the child presses BOOT to talk again, per the approved
// interaction design.
void ConversationManager::requestGoodbye() {
  s_goodbyeRequested = true;
  LOG_I(LOG_TAG_CONV, "User farewell — goodbye queued");
}

// ─── Goodbye turn (Slice 3) ────────────────────────────────────────────────
// Runs ONLY on the conversation task, only after the follow-up window truly
// expired with zero detected speech. Speaks ONE short goodbye through the
// configured provider's existing TTS pipeline (no LLM call — the sentence is
// pre-defined, so an inactive child never waits on a network round-trip),
// then clears the conversation history and returns to idle. It never
// re-arms a follow-up window: the conversation is over by definition,
// so the goodbye can never loop.
void ConversationManager::runGoodbyeTurn() {
  // Never speak a goodbye over a live turn (caller guarantees idle; belt &
  // braces for a BOOT-cancel that ran between the latch and the drain).
  if (s_state != ConversationState::IDLE) {
    LOG_D(LOG_TAG_CONV, "Goodbye skipped — turn active (state=%d)", (int)s_state);
    return;
  }
  static uint32_t goodbyeSessionId = 0;
  const uint32_t sessionId = ++goodbyeSessionId;
  s_cancelRequested = false;

  // The conversation ends here: reset the context BEFORE speaking so the
  // next session (BOOT press) starts fresh even if the goodbye is interrupted.
  s_history = "";
  LOG_I(LOG_TAG_CONV, "[%lu] Conversation ended — speaking goodbye, history cleared",
        (unsigned long)sessionId);

  const String text = followUpGoodbyeText();
  s_state = ConversationState::THINKING;
  AudioManager::stop();
  DisplayManager::showConversationThinking();

  bool spoke = false;
  if (isGroqProvider()) {
    spoke = speakViaGroqTts(text, s_cancelRequested, sessionId);
  } else {
    String path = synthesizeSpeechDirect(text, s_cancelRequested, sessionId);
    if (path.length() > 0 && !s_cancelRequested) {
      s_state = ConversationState::RESPONDING;
      LOG_I(LOG_TAG_CONV, "[%lu] Playback started: %s", (unsigned long)sessionId, path.c_str());
      if (AudioManager::playFile(path)) {
        // Wait for natural end / cancel — same loop as runTurn's RESPONDING.
        while (s_state == ConversationState::RESPONDING) {
          if (AudioManager::getState() == PlaybackState::STOPPED) break;
          vTaskDelay(pdMS_TO_TICKS(100));
        }
        spoke = AudioManager::wasLastPlaybackSuccessful();
      } else {
        LOG_E(LOG_TAG_CONV, "[%lu] Goodbye playback could not be queued", (unsigned long)sessionId);
      }
    }
  }

  if (s_cancelRequested) {
    LOG_I(LOG_TAG_CONV, "[%lu] Goodbye cancelled — staying idle", (unsigned long)sessionId);
    return;  // cancel() already restored the home screen
  }
  if (!spoke) {
    // TTS failed (offline/no key): show the goodbye as text like the
    // pipeline-failure path — the conversation still ends and returns idle.
    LOG_W(LOG_TAG_CONV, "[%lu] Goodbye TTS failed — text-only fallback", (unsigned long)sessionId);
    DisplayManager::showConversationResponse(text);
    vTaskDelay(pdMS_TO_TICKS(3000));
    if (s_cancelRequested) return;  // cancelled during the text hold
  }
  s_state = ConversationState::IDLE;
  DisplayManager::returnToIdle();
  LOG_I(LOG_TAG_CONV, "[%lu] Goodbye complete — returning to idle", (unsigned long)sessionId);
}

void ConversationManager::runTurn(const String &text) {
  static uint32_t responseSessionId = 0;
  const uint32_t sessionId = ++responseSessionId;
  s_activeSessionId = sessionId;
  // Diagnostic: which provider (and models) this turn will use — pinpoints
  // a mis-routed turn before any request is sent (never logs API keys).
  LOG_I(LOG_TAG_CONV, "Turn start: aiProvider='%s', aiModel='%s'",
        ConfigManager::getString(ConfigManager::KEY_AI_PROVIDER, "local").c_str(),
        ConfigManager::getString(ConfigManager::KEY_AI_MODEL, "").c_str());
  // Per-device assistant settings that this turn's system prompt will use —
  // verifies the dashboard → heartbeat → NVS → prompt chain on the device
  // (name/role never contain secrets; role is summarized by its length).
  LOG_I(LOG_TAG_CONV, "Assistant config: name='%s' lang='%s' (role %u chars)",
        SettingsManager::getAssistantName().c_str(),
        SettingsManager::getLanguage().c_str(),
        (unsigned)SettingsManager::getAssistantRole().length());

  // ── Groq pipeline dispatch (tested fast path) ───────────────────────
  // Provider "groq" (dashboard Device Settings) runs the whole turn through
  // the tested Groq implementation: LLM + streamed TTS (STT already routed
  // in SpeechManager). The FSM/cancel semantics are identical.
  if (isGroqProvider()) {
    runGroqTurn(text, sessionId);
    return;
  }

  s_cancelRequested = false;
  s_state = ConversationState::THINKING;

  // Stop any reminder alert / queued cues that would collide with the
  // conversation phases. AudioManager::stop() is a no-op when idle, so this
  // is always safe. (The short-press flow already stops media before STT.)
  AudioManager::stop();

  DisplayManager::showConversationThinking();
  LOG_I(LOG_TAG_CONV, "[%lu] LLM generation started (%u chars question)",
        (unsigned long)sessionId, (unsigned)text.length());
  LOG_I(LOG_TAG_CONV, "THINKING (%u chars history)", (unsigned)s_history.length());

  // ── THINKING: produce the spoken response (the real pipeline) ────────────
  // MCP stage 1: when custom-device tools are registered, run the LLM loop
  // (assistant turn + local tool execution + tool-result turn). The function
  // returns the final spoken sentence — everything else below (TTS, cancel,
  // history) is unchanged. Stage 2: also run the loop when external
  // integration tools are cached (the device controls other rooms too).
  String answer;
  if ((McpServer::toolCount() > 0 || s_remoteToolsJson.length() > 0) && isToolProvider()) {
    answer = callLlmWithTools(text, sessionId);
  } else {
    answer = callLlm(text, sessionId);
  }
  LOG_I(LOG_TAG_CONV, "[%lu] LLM completed: text=%u chars (finish_reason logged above)",
        (unsigned long)sessionId, (unsigned)answer.length());
  logAnswerPreview(answer);
  String ttsPath;
  if (answer.length() > 0) {
    LOG_I(LOG_TAG_CONV, "[%lu] TTS request started: text=%u chars",
          (unsigned long)sessionId, (unsigned)answer.length());
    ttsPath = synthesizeSpeechDirect(answer, s_cancelRequested, sessionId);
    if (ttsPath.length() == 0) {
      LOG_W(LOG_TAG_CONV, "TTS synthesis failed for the answer");
    }
  } else {
    LOG_W(LOG_TAG_CONV, "LLM call failed");
  }
  if (s_cancelRequested) {
    // cancel() already restored the home screen; exit without touching it.
    LOG_I(LOG_TAG_CONV, "[%lu] Cancelled during THINKING: turn discarded",
          (unsigned long)sessionId);
    return;
  }

  // Remember the FULL exchange (question + answer) so follow-up questions
  // reach the LLM with real context. Only stored after the pipeline
  // succeeded — failed turns must not pollute future context.
  rememberExchange(text, answer);

  if (ttsPath.length() == 0) {
    // Pipeline failed (LLM or TTS or no network). Speak the fixed apology
    // through the same AudioManager path so the behavior is identical.
    LOG_W(LOG_TAG_CONV, "Pipeline failed — speaking fallback response");
    ttsPath = synthesizeSpeechDirect(PIPELINE_FAIL_RESPONSE, s_cancelRequested, sessionId);
    if (s_cancelRequested) return;  // cancel() already restored the home screen
    if (ttsPath.length() == 0) {
      // Even the apology failed (offline). Show it as text and end the turn.
      LOG_E(LOG_TAG_CONV, "Fallback TTS also failed — text-only response");
      s_state = ConversationState::RESPONDING;
      DisplayManager::showConversationResponse(PIPELINE_FAIL_RESPONSE);
      vTaskDelay(pdMS_TO_TICKS(3000));
      if (s_cancelRequested) return;  // cancelled during the text hold
      s_state = ConversationState::IDLE;
      DisplayManager::returnToIdle();
      LOG_I(LOG_TAG_CONV, "Turn complete (text-only) → IDLE");
      return;
    }
  }

  // ── RESPONDING: play the synthesized answer ───────────────────────────────
  // Uses the EXISTING AudioManager pipeline: PlaybackStarted shows the
  // now-playing view, stop() works, volume applies — identical to media.
  if (s_cancelRequested) return;  // cancelled while TTS was synthesizing
  s_state = ConversationState::RESPONDING;
  LOG_I(LOG_TAG_CONV, "[%lu] Playback started: %s", (unsigned long)sessionId, ttsPath.c_str());
  if (!AudioManager::playFile(ttsPath)) {
    LOG_E(LOG_TAG_CONV, "[%lu] Playback could not be queued", (unsigned long)sessionId);
  }

  // Wait for playback to end. AudioManager::stop() (any source) publishes
  // PlaybackStopped and sets state STOPPED; the Boot-cancel path also flips
  // s_state to IDLE, which this loop observes and exits cleanly.
  unsigned long lastProgressLogMs = millis();
  while (s_state == ConversationState::RESPONDING) {
    if (AudioManager::getState() == PlaybackState::STOPPED) {
      break;
    }
    if (millis() - lastProgressLogMs >= 1000) {
      lastProgressLogMs = millis();
      LOG_I(LOG_TAG_CONV, "[%lu] Playback progress: %u ms / %u ms (%d%%)",
            (unsigned long)sessionId, (unsigned)AudioManager::getPlaybackPositionMs(),
            (unsigned)AudioManager::getPlaybackDurationMs(), AudioManager::getPlaybackProgress());
    }
    vTaskDelay(pdMS_TO_TICKS(100));
  }

  // Natural end of the turn (the cancel path already restored IDLE).
  if (s_state == ConversationState::RESPONDING) {
    const bool playbackSucceeded = AudioManager::wasLastPlaybackSuccessful();
    if (!playbackSucceeded) {
      LOG_W(LOG_TAG_CONV, "[%lu] TTS file playback failed before EOF", (unsigned long)sessionId);
    }
    s_state = ConversationState::IDLE;
    DisplayManager::returnToIdle();
    LOG_I(LOG_TAG_CONV, "[%lu] Playback %s; returned to idle", (unsigned long)sessionId,
          playbackSucceeded ? "ended naturally" : "failed/interrupted");
    LOG_I(LOG_TAG_CONV, "Turn complete → IDLE");
#if CONVERSATION_FOLLOWUP_ENABLED
    // Slice 3: after a SUCCESSFUL spoken answer, open one bounded follow-up
    // listening window so the child can keep talking without pressing BOOT.
    // SpeechManager consumes the request only once everything is idle (chime
    // → 200 ms → listen). This is the ONLY re-arm site: cancelled turns and
    // pipeline-failure paths above never re-arm by design.
    SpeechManager::requestFollowUpListening();
#endif
  }
}

// ─── Groq pipeline (ported from the tested GROQ_CHATBOT reference) ──────────
// Runs when the dashboard Device Settings AI Provider = "groq". Sequence is
// the field-tested one: chat completions (gpt-oss-120b, reasoning_effort=
// low) → audio/speech (orpheus, WAV) with the WAV header parsed and the PCM
// streamed to the speaker through the existing AudioManager path. TLS stays
// VALIDATED — Google Trust Services signs api.groq.com with the same GTS
// Root R4 already pinned for api.openai.com (NOT setInsecure()).

bool ConversationManager::isGroqProvider() {
  String provider = ConfigManager::getString(ConfigManager::KEY_AI_PROVIDER, "local");
  provider.trim();
  provider.toLowerCase();
  return provider == "groq";
}

// HTTP status line + headers reader (tested reference's readHeaders,
// tightened to the fields this pipeline needs).
static int groqReadHeaders(WiFiClientSecure &client, bool *chunked,
                           long *contentLength, uint32_t timeoutMs) {
  int status = 0;
  *chunked = false;
  *contentLength = -1;
  uint32_t deadline = millis() + timeoutMs;
  String line;
  bool firstLine = true;
  while (millis() < deadline) {
    if (!client.available()) {
      if (!client.connected()) break;
      vTaskDelay(pdMS_TO_TICKS(2));
      continue;
    }
    char c = client.read();
    if (c == '\n') {
      line.trim();
      if (line.length() == 0) return status;  // end of headers
      if (firstLine) {
        int space = line.indexOf(' ');
        if (space > 0) {
          status = line.substring(space + 1, space + 4).toInt();
        }
        firstLine = false;
      } else {
        String lower = line;
        lower.toLowerCase();
        if (lower.startsWith("transfer-encoding:") && lower.indexOf("chunked") >= 0) {
          *chunked = true;
        }
        if (lower.startsWith("content-length:")) {
          *contentLength = line.substring(15).toInt();
        }
      }
      line = "";
    } else if (c != '\r') {
      line += c;
    }
  }
  return status;
}

// Chunked/identity body reader (tested reference's BodyReader). Decodes hex
// chunk framing so TTS PCM can be streamed incrementally from either
// transfer encoding.
class GroqBodyReader {
public:
  WiFiClientSecure &client;
  bool chunked;
  long remaining;
  bool finished;
  bool timedOut;
  bool terminalChunkSeen;
  size_t totalBytesRead;

  GroqBodyReader(WiFiClientSecure &c, bool isChunked, long length)
    : client(c), chunked(isChunked), remaining(isChunked ? 0 : length),
      finished(false), timedOut(false), terminalChunkSeen(false), totalBytesRead(0) {}

  bool isComplete() const {
    if (chunked) return terminalChunkSeen && !timedOut;
    if (remaining >= 0) return remaining == 0 && !timedOut;
    return finished && !timedOut;  // EOF-delimited body
  }

  bool nextChunk(uint32_t deadline) {
    while (chunked && remaining == 0 && !finished) {
      String line;
      bool gotLine = false;
      while (millis() < deadline) {
        if (!client.available()) {
          if (!client.connected()) { finished = true; return false; }
          vTaskDelay(pdMS_TO_TICKS(1));
          continue;
        }
        char c = client.read();
        if (c == '\n') { gotLine = true; break; }
        if (c != '\r') line += c;
      }
      if (!gotLine) return false;  // stall waiting for the next chunk — NOT the end
      line.trim();
      if (line.length() == 0) continue;
      remaining = strtol(line.c_str(), nullptr, 16);
      if (remaining == 0) {
        terminalChunkSeen = true;
        finished = true;
        return false;
      }
    }
    if (!chunked && remaining == 0) finished = true;
    return !finished;
  }

  int readByte(uint32_t timeoutMs = 15000) {
    uint32_t deadline = millis() + timeoutMs;
    while (!finished) {
      if (!nextChunk(deadline)) return -1;
      if (client.available()) {
        if (remaining > 0) remaining--;
        int value = client.read();
        if (value >= 0) totalBytesRead++;
        return value;
      }
      if (!client.connected()) { finished = true; return -1; }
      if (millis() > deadline) { finished = true; timedOut = true; return -1; }
      vTaskDelay(pdMS_TO_TICKS(1));
    }
    return -1;
  }

  size_t read(uint8_t *buffer, size_t length, uint32_t timeoutMs = 15000) {
    size_t received = 0;
    uint32_t deadline = millis() + timeoutMs;
    while (received < length && !finished) {
      if (!nextChunk(deadline)) break;
      int available = client.available();
      if (available <= 0) {
        if (!client.connected()) { finished = true; break; }
        // Stall: leave `finished` FALSE so the caller can retry the read —
        // a network pause mid-response must not be mistaken for the end.
        if (millis() > deadline) break;
        vTaskDelay(pdMS_TO_TICKS(1));
        continue;
      }
      size_t amount = length - received;
      if (remaining >= 0 && amount > (size_t)remaining) amount = (size_t)remaining;
      if (amount > (size_t)available) amount = (size_t)available;
      int r = client.read(buffer + received, amount);
      if (r <= 0) {
        if (!client.connected()) { finished = true; break; }
        vTaskDelay(pdMS_TO_TICKS(1));
        continue;
      }
      received += r;
      totalBytesRead += (size_t)r;
      if (remaining > 0) remaining -= r;
      deadline = millis() + timeoutMs;
    }
    return received;
  }
};

// Mono 16-bit PCM → existing AudioManager speaker path (device volume, I²S
// reconfiguration per rate). IMPORTANT: AudioManager's I²S runs in
// I2S_CHANNEL_FMT_ONLY_LEFT mono mode and playWavFile feeds writePcm one
// sample per frame — samples must be passed 1:1. Duplicating them (the
// tested sketch's stereo-slot pattern) would play every sample twice =
// half-speed "slow motion" audio.
static size_t groqPlayMonoPcm(const uint8_t *source, size_t bytes, int sampleRate) {
  size_t remaining = bytes / 2;
  const int16_t *samples = (const int16_t *)source;
  size_t queued = 0;
  // 1024-sample chunks: fits writePcm's s_scaledBuf[1152] for volume scaling.
  while (remaining > 0) {
    size_t count = (remaining > 1024) ? 1024 : remaining;
    size_t accepted = AudioManager::writePcm(samples, count, sampleRate);
    queued += accepted;
    if (accepted != count) break;
    samples += count;
    remaining -= count;
  }
  return queued;
}

void ConversationManager::runGroqTurn(const String &text, uint32_t sessionId) {
  s_cancelRequested = false;
  s_state = ConversationState::THINKING;

  // Stop any reminder alert / queued cues that would collide with the
  // conversation phases (same as the OpenAI path).
  AudioManager::stop();

  DisplayManager::showConversationThinking();
  LOG_I(LOG_TAG_CONV, "[%lu] LLM generation started (%u chars question)",
        (unsigned long)sessionId, (unsigned)text.length());
  LOG_I(LOG_TAG_CONV, "THINKING (groq, %u chars history, llm=%s, tts=%s)",
        (unsigned)s_history.length(),
        ConfigManager::getString(ConfigManager::KEY_AI_MODEL, GROQ_LLM_MODEL).c_str(),
        ConfigManager::getString(ConfigManager::KEY_TTS_MODEL, GROQ_TTS_MODEL).c_str());

  // ── THINKING: Groq LLM ────────────────────────────────────────────────
  // MCP stage 1: when custom-device tools are registered, run the tool loop
  // against Groq's OpenAI-compatible endpoint (same function-calling dialect
  // as the OpenAI path — one implementation serves both providers).
  String answer;
  if ((McpServer::toolCount() > 0 || s_remoteToolsJson.length() > 0) && isToolProvider()) {
    answer = callLlmWithTools(text, sessionId);
  } else {
    unsigned long llmT0 = millis();
    answer = callGroqLlm(text, sessionId);
    LOG_I(LOG_TAG_CONV, "[timing] VAD-end-to-LLM-text %lu ms (LLM request %lu ms)",
          s_utteranceFinalizedMs ? (unsigned long)(millis() - s_utteranceFinalizedMs) : 0UL,
          (unsigned long)(millis() - llmT0));
  }
  LOG_I(LOG_TAG_CONV, "[%lu] LLM completed: text=%u chars (finish_reason logged above)",
        (unsigned long)sessionId, (unsigned)answer.length());
  logAnswerPreview(answer);
  bool spoke = false;
  if (answer.length() > 0 && !s_cancelRequested) {
    LOG_I(LOG_TAG_CONV, "[%lu] TTS request started: text=%u chars",
          (unsigned long)sessionId, (unsigned)answer.length());
    spoke = speakViaGroqTts(answer, s_cancelRequested, sessionId);
  } else if (answer.length() == 0) {
    LOG_W(LOG_TAG_CONV, "Groq LLM call failed");
  }
  if (s_cancelRequested) {
    LOG_I(LOG_TAG_CONV, "Cancelled during THINKING (groq)");
    s_state = ConversationState::IDLE;
    DisplayManager::returnToIdle();
    return;
  }

  if (!spoke) {
    // Pipeline failed — speak the fixed apology through the same Groq path;
    // if that also fails (offline), show it as text like the OpenAI path.
    LOG_W(LOG_TAG_CONV, "Groq pipeline failed — speaking fallback response");
    if (s_cancelRequested) return;
    spoke = speakViaGroqTts(PIPELINE_FAIL_RESPONSE, s_cancelRequested, sessionId);
    if (!spoke) {
      if (s_cancelRequested) return;
      DisplayManager::showConversationResponse(PIPELINE_FAIL_RESPONSE);
      vTaskDelay(pdMS_TO_TICKS(3000));
      if (s_cancelRequested) return;  // cancelled during the text hold
      s_state = ConversationState::IDLE;
      DisplayManager::returnToIdle();
      LOG_I(LOG_TAG_CONV, "Turn complete (groq, text-only) → IDLE");
      return;
    }
  }

  // A cancel during the fallback speak has already restored the home screen.
  if (s_cancelRequested) return;
  // Remember the FULL exchange so follow-ups reach the LLM with real context
  // (same policy as the OpenAI path: the raw answer is stored, even when the
  // pipeline partially failed — failed turns must not leak fallback text
  // into future context).
  rememberExchange(text, answer);

  s_state = ConversationState::IDLE;
  DisplayManager::returnToIdle();
  LOG_I(LOG_TAG_CONV, "[%lu] Playback %s; returned to idle",
        (unsigned long)sessionId, spoke ? "ended naturally" : "failed/interrupted");
  LOG_I(LOG_TAG_CONV, "Turn complete (groq) → IDLE");
#if CONVERSATION_FOLLOWUP_ENABLED
  SpeechManager::requestFollowUpListening();
#endif
}

// ─── Groq LLM (chat completions) ─────────────────────────────────────────────

String ConversationManager::callGroqLlm(const String &question, uint32_t sessionId) {
  String apiKey = ConfigManager::getString(ConfigManager::KEY_AI_API_KEY, "");
  if (apiKey.length() == 0) {
    LOG_W(LOG_TAG_CONV, "callGroqLlm: no AI API key configured");
    return "";
  }

  String model = ConfigManager::getString(ConfigManager::KEY_AI_MODEL, GROQ_LLM_MODEL);
  if (model.length() == 0) model = GROQ_LLM_MODEL;

  // Proper role-turn history (tested reference format — better follow-up
  // context than the OpenAI path's flattened transcript).
  String body = "{\"model\":\"" + jsonEscape(model) +
                "\",\"temperature\":" + String(GROQ_LLM_TEMPERATURE, 2) +
                ",\"max_tokens\":" + String(GROQ_LLM_MAX_TOKENS) +
                ",\"reasoning_effort\":\"" GROQ_LLM_REASONING "\",\"messages\":[";
  body += "{\"role\":\"system\",\"content\":\"" + jsonEscape(buildSystemPrompt()) + "\"}";

  // Bounded context — the tested reference's fast-response policy: the LLM
  // sees the system prompt plus only the last few exchanges. Groq hosts bill
  // every history token on the way in, and a multi-KB prompt measurably
  // delays the model's first token, so the request carries a rolling
  // GROQ_LLM_HISTORY_TURNS-exchange window (same approach as the tested
  // fast-path) — a larger buffer is almost always worth removing first.
  // Bounds the REQUEST only: the on-device transcript (s_history), the
  // THINKING log, rememberExchange and every getHistory() consumer are
  // unchanged, so follow-up behavior and the display never observe this.
  // Empty lines and turns with no content are skipped so a failed earlier
  // turn can never reach the API as {"content":""}.
  static const unsigned LLM_CONTEXT_MESSAGES = GROQ_LLM_HISTORY_TURNS * 2;
  String histRole[LLM_CONTEXT_MESSAGES];
  String histContent[LLM_CONTEXT_MESSAGES];
  unsigned histCount = 0;
  unsigned histCursor = 0;  // once full, the oldest slot is overwritten first
  String hist = getHistory();
  int idx = 0;
  while (idx >= 0 && (int)hist.length() > idx) {
    int nl = hist.indexOf('\n', idx);
    if (nl < 0) break;
    String line = hist.substring(idx, nl);
    idx = nl + 1;
    String roleContent = "";
    const char *role = nullptr;
    if (line.startsWith("User: ")) {
      role = "user";
      roleContent = line.substring(6);
    } else if (line.startsWith("Assistant: ")) {
      role = "assistant";
      roleContent = line.substring(11);
    }
    if (role == nullptr || roleContent.length() == 0) continue;
    // NOTE: each turn is a full JSON object — the opening { after the comma
    // is required (missing it produced "invalid character ':' after array
    // element" HTTP 400 on every turn that had history). Escaped once here;
    // emission below appends exactly these ready-to-send fragments.
    histRole[histCursor] = String(role);
    histContent[histCursor] = jsonEscape(roleContent);
    histCursor = (histCursor + 1) % LLM_CONTEXT_MESSAGES;
    if (histCount < LLM_CONTEXT_MESSAGES) histCount++;
  }
  // Emit oldest→newest in conversation order (oldest slot starts the wrap).
  for (unsigned n = 0; n < histCount; n++) {
    unsigned i = (histCount < LLM_CONTEXT_MESSAGES) ? n : (histCursor + n) % LLM_CONTEXT_MESSAGES;
    body += String(",{\"role\":\"") + histRole[i] + "\",\"content\":\"" + histContent[i] + "\"}";
  }
  body += ",{\"role\":\"user\",\"content\":\"" + jsonEscape(question) + "\"}]}";

  // Request with transport-headroom retry: attempt 1 as before; on a transport
  // failure (code <= 0: DNS/TLS/connect/socket — in the field this is the
  // ~35 KB handshake block being squeezed by the persistent backend heartbeat
  // session, the same wedge observed on STT) free that session and retry once.
  // HTTP-level errors (4xx/5xx) keep the original no-retry behavior.
  int code = 0;
  String resp;
  for (int attempt = 0; attempt < 2 && resp.length() == 0; attempt++) {
    std::unique_ptr<WiFiClientSecure> tls(new WiFiClientSecure());
    tls->setCACert(GTS_ROOT_R4_PEM);
    tls->setHandshakeTimeout(15);

    HTTPClient http;
    http.setConnectTimeout(10000);
    http.setTimeout(30000);  // tested 30 s LLM window
    if (!http.begin(*tls, "https://" GROQ_HOST "/openai/v1/chat/completions")) {
      LOG_E(LOG_TAG_CONV, "callGroqLlm: http.begin() failed%s",
            attempt > 0 ? " (retry)" : "");
      return "";
    }
    http.addHeader("Authorization", "Bearer " + apiKey);
    http.addHeader("Content-Type", "application/json");
    http.setReuse(false);

    unsigned long t0 = millis();
    code = http.POST((uint8_t *)body.c_str(), body.length());
    LOG_I(LOG_TAG_CONV, "[%lu] Groq LLM: HTTP %d in %lu ms (%u bytes request, attempt %d)",
          (unsigned long)sessionId, code, (unsigned long)(millis() - t0),
          (unsigned)body.length(), attempt + 1);
    if (code == 200) {
      resp = http.getString();
      http.end();
      break;
    }
    String err = (code > 0) ? http.getString() : String("");
    if (err.length() > 160) err = err.substring(0, 160);
    LOG_E(LOG_TAG_CONV, "[%lu] callGroqLlm: HTTP %d %s", (unsigned long)sessionId, code, err.c_str());
    http.end();
    if (code > 0) break;  // definitive API error — original behavior, no retry
    // Transport failure: hand the heartbeat session's reserved handshake RAM
    // back to the heap and retry once (same heap hand-off as the STT fix).
    WebApiClient::releaseBackendTls();
    delay(50);
  }
  if (resp.length() == 0) return "";
  LOG_I(LOG_TAG_CONV, "[%lu] Groq LLM: response received (%u bytes)",
        (unsigned long)sessionId, (unsigned)resp.length());

  // Prefer the SDK-style shape used by gpt-oss reasoning models: the spoken
  // text sits in choices[0].message.content; reasoning lives separately and
  // must NOT be spoken. Fall back to the raw \"content\" scan (same parser
  // contract as the OpenAI path) when the JSON parse fails.
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, resp);
  if (!err) {
    if (doc["error"]["message"].is<const char *>()) {
      LOG_E(LOG_TAG_CONV, "[%lu] Groq LLM error: %s", (unsigned long)sessionId,
            (const char *)doc["error"]["message"]);
      return "";
    }
    const char *content = doc["choices"][0]["message"]["content"] | "";
    String answer = String(content);
    answer.trim();
    if (answer.length() > 0) {
      const char *finishReason = doc["choices"][0]["finish_reason"] | "unknown";
      LOG_I(LOG_TAG_CONV, "[%lu] Groq LLM parsed final answer: %u chars, finish_reason=%s",
            (unsigned long)sessionId, (unsigned)answer.length(), finishReason);
      // Token-limit handling: keep complete sentences, never speak a hanging
      // clause (existing code — now explicitly labeled).
      return handleLLMCompletionLimit(answer, finishReason, sessionId);
    }
    LOG_W(LOG_TAG_CONV, "[%lu] Groq LLM: empty content field", (unsigned long)sessionId);
    return "";
  }

  LOG_W(LOG_TAG_CONV, "[%lu] Groq LLM: JSON parse failed (%s) — falling back to text scan",
        (unsigned long)sessionId, err.c_str());
  int cIdx = resp.indexOf("\"content\"");
  if (cIdx < 0) return "";
  int colon = resp.indexOf(':', cIdx);
  int qs = resp.indexOf('"', colon + 1);
  if (colon < 0 || qs < 0) return "";
  String content;
  for (int i = qs + 1; i < (int)resp.length(); i++) {
    char c = resp[i];
    if (c == '\\' && i + 1 < (int)resp.length()) {
      char n = resp[i + 1];
      if (n == '"' || n == '\\' || n == '/') { content += n; i++; continue; }
      if (n == 'n') { content += '\n'; i++; continue; }
      content += c;
      continue;
    }
    if (c == '"') break;
    content += c;
  }
  content.trim();
  LOG_I(LOG_TAG_CONV, "[%lu] Groq LLM fallback parser answer: %u chars, finish_reason unavailable",
        (unsigned long)sessionId, (unsigned)content.length());
  return content;
}

// ─── Groq TTS (streamed straight to the speaker — the tested fast path) ──────
// POST /openai/v1/audio/speech { model: orpheus, voice: diana,
// response_format: wav, input: text } → 44-byte WAV header (rate read from
// the header) → PCM. The PCM is NOT written to SD: it is prebuffered
// (GROQ_TTS_PREBUFFER) and streamed to AudioManager::writePcm so playback
// starts as early as possible with the existing volume/I²S handling.

bool ConversationManager::speakViaGroqTts(const String &text,
                                          const volatile bool &cancelToken,
                                          uint32_t sessionId) {
  static const size_t GROQ_ORPHEUS_MAX_CHARS = 200;

  // Groq Orpheus rejects inputs above 200 characters. Count UTF-8 code points,
  // not String bytes, so Arabic and other multibyte text retain the provider's
  // character limit. Split longer answers at word/sentence boundaries.
  // Requiring each non-final segment to be at least half that size guarantees
  // the bounded input capacity cannot expand past MAX_TTS_CHUNKS.
  //
  // Split target BELOW the provider cap (field-evidenced mitigation for the
  // "reply stops mid-sentence" bug): Orpheus can end generation EARLY — its
  // stream closes cleanly (clean HTTP EOF, no truncation marker) with far less
  // audio than the text needs. Field sample KIDS-D8189C 17:33: a 138-char
  // answer delivered 57,600 bytes = 1.2 s (417 B/char) while every other turn
  // produces ~2300–3700 B/char at the same settings — the provider emitted its
  // end-of-speech early, and because the whole ≤200-char answer was ONE chunk,
  // the early end ended the WHOLE response. With a ~120-char split target the
  // answer becomes several ordered chunks, so one early-EOS loses at most one
  // segment while the bounded chunk-recovery policy below keeps the rest of
  // the answer playing (silence between the truncation point and the next
  // chunk boundary — the next request starts right after the previous drain).
  static const size_t GROQ_TTS_SPLIT_TARGET_CHARS = 120;

  static const unsigned MAX_TTS_CHUNKS = 32;
  static const size_t MIN_TTS_CHUNK_CHARS = 100;
  size_t totalChars = 0;
  for (size_t i = 0; i < text.length(); i++) {
    if (((uint8_t)text[i] & 0xC0U) != 0x80U) totalChars++;
  }
  if (totalChars > MAX_TTS_CHUNKS * MIN_TTS_CHUNK_CHARS) {
    LOG_E(LOG_TAG_CONV, "[%lu] Groq TTS text exceeds bounded input capacity (%u chars)",
          (unsigned long)sessionId, (unsigned)(MAX_TTS_CHUNKS * MIN_TTS_CHUNK_CHARS));
    return false;
  }
  if (!AudioManager::beginPcmStream()) {
    LOG_E(LOG_TAG_CONV, "[%lu] Groq TTS: speaker output is busy", (unsigned long)sessionId);
    return false;
  }
  const uint32_t streamGeneration = AudioManager::getPcmStreamGeneration();
  s_state = ConversationState::RESPONDING;
  DisplayManager::showConversationResponse(text);
  size_t offset = 0;
  unsigned chunkCount = 0;
  while (offset < text.length()) {
    if (cancelToken || AudioManager::getPcmStreamGeneration() != streamGeneration) {
      AudioManager::endPcmStream();
      return false;
    }
    if (chunkCount >= MAX_TTS_CHUNKS) {
      LOG_E(LOG_TAG_CONV, "[%lu] Groq TTS: answer requires more than %u chunks",
            (unsigned long)sessionId, MAX_TTS_CHUNKS);
      AudioManager::endPcmStream();
      return false;
    }

    // Fill toward the split target, NOT the provider's 200-char cap. The cap
    // is still enforced inside speakViaGroqTtsChunk for validation.
    size_t end = offset;
    size_t chunkChars = 0;
    while (end < text.length() && chunkChars < GROQ_TTS_SPLIT_TARGET_CHARS) {
      const uint8_t lead = (uint8_t)text[end];
      size_t codePointBytes = (lead & 0x80U) == 0 ? 1 :
                              (lead & 0xE0U) == 0xC0U ? 2 :
                              (lead & 0xF0U) == 0xE0U ? 3 :
                              (lead & 0xF8U) == 0xF0U ? 4 : 1;
      if (end + codePointBytes > text.length()) codePointBytes = 1;
      end += codePointBytes;
      chunkChars++;
    }
    if (end < text.length()) {
      const int sentenceAt = text.lastIndexOf('.', (unsigned int)(end - 1));
      const int spaceAt = text.lastIndexOf(' ', (unsigned int)(end - 1));
      size_t preferredEnd = end;
      if (sentenceAt >= 0 && (size_t)sentenceAt >= offset + 60) {
        preferredEnd = (size_t)sentenceAt + 1;
      } else if (spaceAt >= 0 && (size_t)spaceAt > offset) {
        preferredEnd = (size_t)spaceAt + 1;  // keep the separator in this chunk
      }
      // Do not split a UTF-8 code point if a punctuation mark lies inside it.
      while (preferredEnd < text.length() && preferredEnd > offset &&
             (((uint8_t)text[preferredEnd] & 0xC0U) == 0x80U)) preferredEnd--;
      size_t preferredChars = 0;
      for (size_t i = offset; i < preferredEnd; i++) {
        if (((uint8_t)text[i] & 0xC0U) != 0x80U) preferredChars++;
      }
      if (preferredChars >= MIN_TTS_CHUNK_CHARS &&
          preferredChars <= GROQ_ORPHEUS_MAX_CHARS) end = preferredEnd;
    }
    if (end <= offset) {
      LOG_E(LOG_TAG_CONV, "[%lu] Groq TTS: no safe chunk boundary", (unsigned long)sessionId);
      AudioManager::endPcmStream();
      return false;
    }
    String chunk = text.substring(offset, end);
    size_t chunkCodePoints = 0;
    for (size_t i = 0; i < chunk.length(); i++) {
      if (((uint8_t)chunk[i] & 0xC0U) != 0x80U) chunkCodePoints++;
    }
    if (chunkCodePoints > GROQ_ORPHEUS_MAX_CHARS) {
      LOG_E(LOG_TAG_CONV, "[%lu] Groq TTS: invalid chunk length %u chars",
            (unsigned long)sessionId, (unsigned)chunkCodePoints);
      AudioManager::endPcmStream();
      return false;
    }
    if (chunk.length() > 0) {
      LOG_I(LOG_TAG_CONV, "[%lu] Groq TTS chunk %u input: %u bytes",
            (unsigned long)sessionId, chunkCount + 1, (unsigned)chunk.length());

      // ── Bounded chunk-failure recovery (the mid-sentence cut-off fix) ──────
      // Policy per chunk request:
      //   • failure BEFORE this chunk's audio started → re-request the SAME
      //     chunk up to the retry bound. Nothing was heard, so replay is not
      //     duplication (the previous chunk drained fully via waitForPcmDrain).
      //   • failure AFTER real audio started → replaying would duplicate the
      //     heard portion; do NOT end the stream. Continue with the remaining
      //     text so the answer does not stop mid-sentence (the worst case is
      //     one bounded ≤200-char chunk lost, always logged explicitly).
      //   • failure with NO audio played anywhere in the response → genuine
      //     pipeline failure → end the stream (runGroqTurn speaks its fallback).
      bool chunkAudioStarted = false;
      bool chunkSpoken = false;
      static const unsigned GROQ_TTS_CHUNK_ATTEMPTS = 3;
      unsigned restAttempts = 0;
      for (unsigned attempt = 1; attempt <= GROQ_TTS_CHUNK_ATTEMPTS; attempt++) {
        if (cancelToken || AudioManager::getPcmStreamGeneration() != streamGeneration) break;
        if (attempt > 1) {
          restAttempts++;
          LOG_I(LOG_TAG_CONV, "[%lu] Groq TTS chunk %u retry %u (no audio of this chunk reached the speaker)",
                (unsigned long)sessionId, chunkCount + 1, attempt - 1);
          vTaskDelay(pdMS_TO_TICKS(400));  // brief backoff between attempts
        }
        chunkSpoken = speakViaGroqTtsChunk(chunk, cancelToken, chunkCount + 1,
                                           sessionId, chunkAudioStarted);
        if (chunkSpoken || cancelToken ||
            AudioManager::getPcmStreamGeneration() != streamGeneration ||
            chunkAudioStarted) {
          break;  // success / cancel / generation change / not safely rereadable
        }
      }

      if (cancelToken || AudioManager::getPcmStreamGeneration() != streamGeneration) {
        AudioManager::endPcmStream();
        return false;
      }

      if (!chunkSpoken && !chunkAudioStarted &&
          AudioManager::getPcmStreamPlayedBytes() == 0) {
        // No audio anywhere in this response yet — clean pipeline failure.
        AudioManager::endPcmStream();
        return false;
      }

      if (!chunkSpoken) {
        LOG_E(LOG_TAG_CONV,
              "[%lu] Groq TTS chunk %u lost after %u attempt(s) (audio %s) — continuing with the remaining text",
              (unsigned long)sessionId, chunkCount + 1,
              1 + restAttempts,
              chunkAudioStarted ? "had started" : "never started");
        // Stream stays open: the following chunks keep the answer going.
      } else {
        chunkCount++;
      }
    }
    offset = end;
  }

  AudioManager::endPcmStream();
  LOG_I(LOG_TAG_CONV, "[%lu] TTS input submitted: %u bytes in %u ordered chunks",
        (unsigned long)sessionId, (unsigned)text.length(), chunkCount);
  LOG_I(LOG_TAG_CONV, "[%lu] Playback ended naturally for %u ordered chunks",
        (unsigned long)sessionId, chunkCount);
  return chunkCount > 0;

}

bool ConversationManager::speakViaGroqTtsChunk(const String &text,
                                                const volatile bool &cancelToken,
                                                unsigned chunkIndex,
                                                uint32_t sessionId,
                                                bool &audioStarted) {
  audioStarted = false;  // reset by definition — a fresh attempt plays nothing yet
  String apiKey = ConfigManager::getString(ConfigManager::KEY_AI_API_KEY, "");
  if (apiKey.length() == 0) {
    LOG_W(LOG_TAG_CONV, "Groq TTS: no AI API key configured");
    return false;
  }

  String model = ConfigManager::getString(ConfigManager::KEY_TTS_MODEL, GROQ_TTS_MODEL);
  if (model.length() == 0) model = GROQ_TTS_MODEL;

  size_t inputCodePoints = 0;
  for (size_t i = 0; i < text.length(); i++) {
    if (((uint8_t)text[i] & 0xC0U) != 0x80U) inputCodePoints++;
  }
  if (inputCodePoints > 200) {
    LOG_E(LOG_TAG_CONV, "[%lu] Groq TTS: chunk %u exceeds 200 characters (%u)",
          (unsigned long)sessionId, chunkIndex, (unsigned)inputCodePoints);
    return false;
  }
  LOG_I(LOG_TAG_CONV, "[%lu] Groq TTS chunk %u request started: %u bytes",
        (unsigned long)sessionId, chunkIndex, (unsigned)text.length());
  String body = "{\"model\":\"" + jsonEscape(model) +
                "\",\"voice\":\"" + jsonEscape(SettingsManager::getTtsVoice()) +
                "\",\"response_format\":\"wav\",\"input\":\"" +
                jsonEscape(text) + "\"}";

  std::unique_ptr<WiFiClientSecure> tls(new WiFiClientSecure());
  tls->setCACert(GTS_ROOT_R4_PEM);
  tls->setHandshakeTimeout(15);
  tls->setTimeout(20);  // seconds, matches the tested socket timeout
  unsigned long ttsT0 = millis();
  if (!tls->connect(GROQ_HOST, 443)) {
    LOG_E(LOG_TAG_CONV, "[%lu] Groq TTS: connection failed", (unsigned long)sessionId);
    return false;
  }

  tls->print(String(
    "POST /openai/v1/audio/speech HTTP/1.1\r\n"
    "Host: " GROQ_HOST "\r\n"
    "Authorization: Bearer " + apiKey + "\r\n"
    "User-Agent: HeyNonu/1.0\r\n"
    "Content-Type: application/json\r\n"
    "Connection: close\r\n"
    "Content-Length: " + String(body.length()) + "\r\n\r\n"));
  tls->print(body);

  bool chunked;
  long contentLength;
  int status = groqReadHeaders(*tls, &chunked, &contentLength, 20000);
  LOG_I(LOG_TAG_CONV, "[%lu] Groq TTS chunk %u: HTTP %d, content-length=%ld, transfer=%s, headers in %lu ms",
        (unsigned long)sessionId, chunkIndex, status, contentLength,
        chunked ? "chunked" : "identity/eof", (unsigned long)(millis() - ttsT0));
  if (status != 200) {
    GroqBodyReader errBody(*tls, chunked, contentLength);
    String error;
    int c;
    while ((c = errBody.readByte()) >= 0 && error.length() < 300) {
      error += (char)c;
    }
    tls->stop();
    LOG_E(LOG_TAG_CONV, "[%lu] Groq TTS: HTTP %d %s",
          (unsigned long)sessionId, status, error.c_str());
    return false;
  }

  GroqBodyReader bodyReader(*tls, chunked, contentLength);

  // ── Parse the WAV header (tested reference) ──────────────────────────────
  uint8_t header[44];
  for (int i = 0; i < 44; i++) {
    int c = bodyReader.readByte();
    if (c < 0) {
      tls->stop();
      LOG_E(LOG_TAG_CONV, "[%lu] Groq TTS: invalid WAV header", (unsigned long)sessionId);
      return false;
    }
    header[i] = (uint8_t)c;
  }
  const uint16_t wavFormat = (uint16_t)header[20] | ((uint16_t)header[21] << 8);
  const uint16_t wavChannels = (uint16_t)header[22] | ((uint16_t)header[23] << 8);
  const uint16_t wavBitsPerSample = (uint16_t)header[34] | ((uint16_t)header[35] << 8);
  uint32_t sampleRate = (uint32_t)header[24] | ((uint32_t)header[25] << 8) |
                        ((uint32_t)header[26] << 16) | ((uint32_t)header[27] << 24);
  if (memcmp(header, "RIFF", 4) != 0 || memcmp(header + 8, "WAVE", 4) != 0 ||
      memcmp(header + 12, "fmt ", 4) != 0 || wavFormat != 1 ||
      wavChannels != 1 || wavBitsPerSample != 16) {
    tls->stop();
    LOG_E(LOG_TAG_CONV, "[%lu] Groq TTS: unsupported WAV encoding (format=%u channels=%u bits=%u)",
          (unsigned long)sessionId,
          wavFormat, wavChannels, wavBitsPerSample);
    return false;
  }
  if (sampleRate < 8000 || sampleRate > 48000) {
    tls->stop();
    LOG_E(LOG_TAG_CONV, "[%lu] Groq TTS: invalid WAV sample rate %u",
          (unsigned long)sessionId, (unsigned)sampleRate);
    return false;
  }
  uint32_t declaredPcmBytes = (uint32_t)header[40] | ((uint32_t)header[41] << 8) |
                              ((uint32_t)header[42] << 16) | ((uint32_t)header[43] << 24);
  bool hasDeclaredPcmSize = declaredPcmBytes != 0xFFFFFFFFUL;

  // The canonical Groq WAV has fmt(16) + data directly; scan forward when a
  // LIST chunk or similar is present (tested reference behavior).
  if (memcmp(header + 36, "data", 4) != 0) {
    uint8_t window[4] = { header[40], header[41], header[42], header[43] };
    int guard = 0;
    while (memcmp(window, "data", 4) != 0 && guard++ < 4096) {
      int c = bodyReader.readByte();
      if (c < 0) {
        tls->stop();
        LOG_E(LOG_TAG_CONV, "[%lu] Groq TTS: data chunk not found", (unsigned long)sessionId);
        return false;
      }
      window[0] = window[1];
      window[1] = window[2];
      window[2] = window[3];
      window[3] = (uint8_t)c;
    }
    uint8_t dataSize[4];
    for (int i = 0; i < 4; i++) {
      int c = bodyReader.readByte();
      if (c < 0) {
        tls->stop();
        LOG_E(LOG_TAG_CONV, "[%lu] Groq TTS: incomplete data-chunk header", (unsigned long)sessionId);
        return false;
      }
      dataSize[i] = (uint8_t)c;
    }
    declaredPcmBytes = (uint32_t)dataSize[0] | ((uint32_t)dataSize[1] << 8) |
                       ((uint32_t)dataSize[2] << 16) | ((uint32_t)dataSize[3] << 24);
    hasDeclaredPcmSize = declaredPcmBytes != 0xFFFFFFFFUL;
  }

  LOG_I(LOG_TAG_CONV, "[%lu] Groq TTS chunk %u: WAV PCM %u Hz, mono, 16-bit",
        (unsigned long)sessionId, chunkIndex, (unsigned)sampleRate);

  // ── Jitter-buffered streaming to the speaker ────────────────────────
  // The cushion (GROQ_TTS_PREBUFFER ≈ 1 s @24 kHz) absorbs short network
  // stalls — MQTT reconnects, mDNS restarts and heartbeat HTTP share the
  // radio with this socket. Playback is paced by writePcm's blocking I²S
  // write (≈42 ms per chunk); a stall now produces a brief pause and a
  // clean resume instead of truncating the response.
  // PSRAM FIRST: this 48 KB jitter buffer is the largest internal-heap block
  // the conversation path allocates. Keeping it out of internal DRAM leaves a
  // contiguous block for the backend heartbeat's TLS handshake, which needs
  // ~35 KB. In production a TTS turn used to consume that block, so the next
  // heartbeat's handshake failed (HTTPClient -1, request never left the device)
  // and the dashboard marked the device offline. PSRAM is already the home of
  // the STT/recording buffers; internal DRAM is only the fallback.
  uint8_t *cushion = (uint8_t *)ps_malloc(GROQ_TTS_PREBUFFER);
  if (!cushion) cushion = (uint8_t *)malloc(GROQ_TTS_PREBUFFER);
  if (!cushion) {
    tls->stop();
    LOG_E(LOG_TAG_CONV, "[%lu] Groq TTS: cushion alloc failed", (unsigned long)sessionId);
    return false;
  }

  size_t cushionLen = 0;
  bool streamEnd = false;
  bool started = false;
  // A stream that truly closes early or exceeds the body inactivity bound
  // must never be reported as a normal, fully spoken answer.
  bool truncated = false;
  size_t pcmBytesReceived = 0;
  size_t playedBytes = 0;  // PCM bytes actually handed to the speaker
  uint32_t startupWaitMs = 0;
  bool playbackStartedLogged = false;
  unsigned long lastPlaybackProgressMs = millis();
  const uint32_t streamGeneration = AudioManager::getPcmStreamGeneration();
  size_t nextProgressBytes = 16 * 1024;
  unsigned long lastBodyProgressMs = millis();
  static const uint32_t BODY_IDLE_TIMEOUT_MS = 15000;  // per HTTP socket inactivity bound

  while (!cancelToken && AudioManager::getPcmStreamGeneration() == streamGeneration) {
    // 1) Top the cushion up from the socket while there is room.
    //    Read bounded increments rather than waiting for a full 48 KB
    //    cushion before the first sound. After startup, 40 ms reads keep
    //    playback flowing while still preserving the larger jitter buffer.
    size_t received = 0;
    uint32_t waitMs = started ? 40 : 100;
    if (!streamEnd && cushionLen < GROQ_TTS_PREBUFFER) {
      size_t readCapacity = started ? (GROQ_TTS_PREBUFFER - cushionLen) : 4096;
      if (readCapacity > GROQ_TTS_PREBUFFER - cushionLen) {
        readCapacity = GROQ_TTS_PREBUFFER - cushionLen;
      }
      if (hasDeclaredPcmSize) {
        if (pcmBytesReceived >= declaredPcmBytes) {
          streamEnd = true;
        } else if (readCapacity > declaredPcmBytes - pcmBytesReceived) {
          readCapacity = declaredPcmBytes - pcmBytesReceived;
        }
      }
      if (!streamEnd) {
        received = bodyReader.read(cushion + cushionLen, readCapacity, waitMs);
      }
      if (bodyReader.finished) streamEnd = true;
      if (received > 0) {
        cushionLen += received;
        pcmBytesReceived += received;
        lastBodyProgressMs = millis();
      }
    }
    if (streamEnd) cushionLen &= ~1UL;  // drop a dangling odd byte at EOF

    // Start as soon as there is a useful initial packet (or a short body
    // reaches EOF). This moves time-to-first-audio without reducing the
    // steady-state jitter cushion once playback is underway.
    if (!started && (cushionLen >= 4096 || (streamEnd && cushionLen > 0))) {
      started = true;
      LOG_I(LOG_TAG_CONV, "[%lu] [timing] TTS first audio ready after %lu ms",
            (unsigned long)sessionId, (unsigned long)(millis() - ttsT0));
    }
    if (!started) {
      // No first audio yet: tolerate provider/network delay rather
      // than treating a short polling interval as an ended response.
      if (streamEnd) break;
      if (received == 0) startupWaitMs += waitMs;
      else startupWaitMs = 0;
      if (millis() - lastBodyProgressMs >= BODY_IDLE_TIMEOUT_MS) {
        truncated = true;
        LOG_E(LOG_TAG_CONV, "[%lu] Groq TTS: no first audio after %lu ms of body inactivity",
              (unsigned long)sessionId, startupWaitMs);
        break;
      }
      continue;
    }

    // 3) Play one paced chunk from the front of the cushion. Only whole
    //    samples are consumed — a dangling odd byte stays queued until it
    //    pairs with the next byte from the socket.
    if (cushionLen > 0) {
      size_t chunk = (cushionLen > 2048) ? 2048 : cushionLen;
      chunk &= ~1UL;
      if (chunk > 0) {
        if (!playbackStartedLogged) {
          playbackStartedLogged = true;
          LOG_I(LOG_TAG_CONV, "[%lu] Playback started: %u Hz PCM, first block=%u bytes",
                (unsigned long)sessionId, (unsigned)sampleRate, (unsigned)chunk);
        }
        size_t acceptedBytes = groqPlayMonoPcm(cushion, chunk, (int)sampleRate) * sizeof(int16_t);
        playedBytes += acceptedBytes;
        if (millis() - lastPlaybackProgressMs >= 1000) {
          lastPlaybackProgressMs = millis();
          LOG_I(LOG_TAG_CONV, "[%lu] Playback progress chunk %u: received=%u, played=%u bytes",
                (unsigned long)sessionId, chunkIndex,
                (unsigned)pcmBytesReceived, (unsigned)playedBytes);
        }
        if (playedBytes >= nextProgressBytes) {
          LOG_I(LOG_TAG_CONV, "[%lu] Groq TTS chunk %u progress: received=%u played=%u bytes",
                (unsigned long)sessionId, chunkIndex,
                (unsigned)pcmBytesReceived, (unsigned)playedBytes);
          nextProgressBytes += 16 * 1024;
        }
        if (acceptedBytes < chunk) {
          truncated = true;
          LOG_E(LOG_TAG_CONV, "[%lu] Groq TTS: speaker accepted %u/%u PCM bytes",
                (unsigned long)sessionId, (unsigned)acceptedBytes, (unsigned)chunk);
          break;
        }
        memmove(cushion, cushion + chunk, cushionLen - chunk);
        cushionLen -= chunk;
      } else if (streamEnd) {
        truncated = true;  // confirmed EOF with an incomplete PCM sample
        break;
      }
    } else if (!streamEnd) {
      // Empty reads are not end-of-stream. Wait for body bytes/EOF, and fail
      // only when the socket has made no progress for the bounded idle window.
      if (millis() - lastBodyProgressMs >= BODY_IDLE_TIMEOUT_MS) {
        truncated = true;
        LOG_E(LOG_TAG_CONV, "[%lu] Groq TTS: body idle for %u ms; response incomplete",
              (unsigned long)sessionId, (unsigned)BODY_IDLE_TIMEOUT_MS);
        break;
      }
      vTaskDelay(pdMS_TO_TICKS(10));
    } else {
      break;  // body consumed and cushion drained → done
    }
  }

  // The WAV data chunk can end before the HTTP entity (for example, a RIFF
  // pad byte or trailing metadata). Consume that tail so HTTP framing is
  // independently confirmed complete without handing non-PCM bytes to I2S.
  if (hasDeclaredPcmSize && pcmBytesReceived == declaredPcmBytes && !cancelToken) {
    uint8_t discard[256];
    const unsigned long drainStartMs = millis();
    unsigned long lastDrainProgressMs = drainStartMs;
    while (!bodyReader.isComplete() && !cancelToken &&
           AudioManager::getPcmStreamGeneration() == streamGeneration) {
      size_t discarded = bodyReader.read(discard, sizeof(discard), 100);
      if (discarded > 0) lastDrainProgressMs = millis();
      else if (!bodyReader.isComplete() && millis() - lastDrainProgressMs >= BODY_IDLE_TIMEOUT_MS) break;
      if (millis() - drainStartMs >= BODY_IDLE_TIMEOUT_MS) break;
    }
  }

  // A clean socket close/HTTP terminator is not sufficient by itself: the
  // WAV data chunk must also contain all bytes it declared. This catches a
  // server-side short WAV even when HTTP framing ended normally.
  bool bodyComplete = bodyReader.isComplete();
  bool pcmComplete = !hasDeclaredPcmSize || pcmBytesReceived == declaredPcmBytes;
  const bool streamCancelled = AudioManager::getPcmStreamGeneration() != streamGeneration;
  if (cancelToken || streamCancelled) {
    // This task owns the PCM reservation, so clear its DMA tail before the
    // outer stream helper releases the output mutex.    i2s_zero_dma_buffer((i2s_port_t)I2S_SPEAKER_PORT);
    audioStarted = started;
    free(cushion);
    LOG_I(LOG_TAG_CONV, "[%lu] Groq TTS chunk %u cancelled during playback",
          (unsigned long)sessionId, chunkIndex);
    return false;
  }
  if (!bodyComplete || !pcmComplete || (pcmBytesReceived & 1U)) {
    truncated = true;
    LOG_W(LOG_TAG_CONV, "[%lu] Groq TTS: incomplete body/WAV (http=%s, PCM=%u/%u bytes)",
          (unsigned long)sessionId, bodyComplete ? "complete" : "incomplete", (unsigned)pcmBytesReceived,
          hasDeclaredPcmSize ? (unsigned)declaredPcmBytes : 0U);
  }

  // I²S writes feed DMA asynchronously. Wait for at most the configured
  // descriptor duration so the next ordered chunk cannot cut off the tail.
  if (started &&
      !AudioManager::waitForPcmDrain(sampleRate)) {
    LOG_W(LOG_TAG_CONV, "[%lu] Groq TTS: final I2S drain failed", (unsigned long)sessionId);
    truncated = true;
  }
  free(cushion);

  if (cancelToken || streamCancelled) {
    // A cancellation that arrived during drain is still handled by the
    // output owner, which clears DMA as it releases the reservation.
    LOG_I(LOG_TAG_CONV, "[%lu] Groq TTS: cancelled mid-playback", (unsigned long)sessionId);
    return false;
  }
  // Provider early-end detection (the mid-speech cut-off bug's one decisive
  // field signature): a stream can close CLEANLY (clean HTTP EOF, body and PCM
  // both "complete", no wire truncation) while carrying far LESS audio than
  // the text needs — that is the provider ending generation early (Orpheus
  // early end-of-speech), not the device or the network. Reference densities
  // from KIDS-D8189C production logs: normal 2300–3700 B/char (48 KB/s speech);
  // the one truncated turn measured 417 B/char (138 chars → 1.2 s of audio).
  if (started && pcmBytesReceived > 0 && inputCodePoints > 0 &&
      pcmBytesReceived / inputCodePoints < 1200) {
    LOG_W(LOG_TAG_CONV,
      "[%lu] Groq TTS chunk %u: audio density %u B/char (< 1200) — provider ended generation EARLY; ~%lu ms of speech for %u chars, the rest of this chunk's text was never voiced",
      (unsigned long)sessionId, chunkIndex,
      (unsigned)(pcmBytesReceived / inputCodePoints),
      (unsigned long)((pcmBytesReceived * 500UL) / (unsigned long)sampleRate),
      (unsigned)inputCodePoints);
  }
  // Diagnostics: how much audio actually reached the speaker, and how the
  // stream ended (a real end-of-body vs a dead socket).
  LOG_I(LOG_TAG_CONV, "[%lu] Groq TTS chunk %u done: generated=%s HTTP body=%s, content-length=%ld, body received=%u, PCM=%u/%u played=%u bytes%s",
        (unsigned long)sessionId, chunkIndex,
        streamEnd ? "ended" : "incomplete", bodyComplete ? "complete" : "incomplete", contentLength,
        (unsigned)bodyReader.totalBytesRead, (unsigned)pcmBytesReceived,
        hasDeclaredPcmSize ? (unsigned)declaredPcmBytes : (unsigned)pcmBytesReceived,
        (unsigned)playedBytes, truncated ? " (TRUNCATED)" : "");
  if (truncated) {
    LOG_W(LOG_TAG_CONV, "[%lu] Groq TTS: stream ended early — reply cut short",
          (unsigned long)sessionId);
  }
  // Expose the actual playback outcome to the caller: `started` false = no
  // audio ever reached the speaker for this chunk (safe to re-request);
  // partial audio already played means the text→audio mapping is lost, so the
  // caller must NOT replay this chunk (it would duplicate what was heard).
  audioStarted = started;
  // `started` false = audio never began (dead socket after HTTP 200) —
  // report failure so the caller speaks its fallback response. `truncated`
  // = the reply really did stop mid-sentence: report that too instead of
  // pretending the whole answer was spoken.
  return started && !truncated;
}

// ─── THE PHASE-2 SEAM ─────────────────────────────────────────────────────────
// The THINKING phase in runTurn() is the integration point: when a backend
// conversation endpoint exists (Phase 2, Fardeen's software), the two calls
// below (callLlm + synthesizeSpeechDirect) are replaced by ONE request that
// returns the spoken answer — the FSM, task, queue, cancel wiring, display
// and button behavior all stay exactly as they are.

// ─── LLM (direct OpenAI chat completions) ────────────────────────────────────
// Mirrors AiMediaMatcher::directLlmChat: same endpoint, same pinned-GTS-Root-
// R4 TLS validation, same content extraction. Differences: the system prompt
// shapes a conversational kid assistant, and the user turn carries the
// bounded conversation history for follow-up context.

// ─── MCP tool-provider gate ──────────────────────────────────────────────────
// Tool calling is only enabled on providers we have wired the loop for. Both
// OpenAI chat completions and Groq's OpenAI-compatible endpoint speak the
// same function-calling dialect, so the SAME code path serves both.
bool ConversationManager::isToolProvider() {
  return true;  // OpenAI path + Groq path both handled (see callLlmWithTools)
}

// ─── LLM with tools (MCP custom-hardware stage 1) ───────────────────────────
// Round-trip sequence (bounded by MCP_MAX_TOOL_ROUNDS):
//
//   1. POST chat/completions WITH "tools":[...] + user text + history.
//   2a. Normal answer  → return it (identical to the legacy path).
//   2b. tool_calls[]   → execute each locally via McpServer::invokeTool(),
//                        append assistant tool_calls + role:"tool" results,
//                        POST again → final spoken sentence.
//   3. Cap the loop: if the model still wants tools after the last allowed
//      round, synthesize a spoken summary from whatever results we got so
//      the child always hears SOMETHING.
//
// History format note: the legacy path sends history as ONE flattened user
// message ("Conversation so far:..."). For tool turns we keep exactly that
// shape plus the new user message, so no history refactor is needed.

// ─── External-integration tools (dashboard-registered devices, stage 2) ──────
// Hero's LOCAL tool registry (McpServer) is preserved UNCHANGED — same tool
// names, schemas, handlers, prompt and cap behavior. What changed: the SAME
// tools array now also carries the owner user's EXTERNAL integration tools
// (e.g. rgb_set_color from a "Kids" room ESP32, described as "[Device: Kids
// Room RGB] ..."), and tool names that are NOT in the local registry are
// executed through the gateway so the REAL external device runs them.

// Cache: one cheap GET per TTL instead of per turn (see the block comment
// above handleUtterance for the latency argument).

// Splice two "[...]" OpenAI/Groq tools arrays into one (both end with ']',
// neither has a trailing comma). Empty side is dropped. An "[]" (or a
// whitespace-only array) in either argument is ALSO treated as empty —
// splicing it as an element would produce [local, []] and the LLM rejects
// the array element (Groq: "'tools.N' : value must be an object").
static bool isEmptyToolArray(const String &a) {
  int first = 0, last = a.length() - 1;
  while (first <= last && isspace((unsigned char)a[first])) first++;
  while (last >= first && isspace((unsigned char)a[last])) last--;
  return (last - first + 1) <= 2;  // '', '[', ']', or "[]"
}

static String mergeToolArrays(const String &local, const String &remote) {
  if (isEmptyToolArray(local)) return isEmptyToolArray(remote) ? String("") : remote;
  if (isEmptyToolArray(remote)) return local;
  // Flat splice: local "[…]" loses its ']' , remote "[…]" loses its LEADING
  // '[' — remote's own trailing ']' then closes the merged array EXACTLY once.
  // (Splicing the full remote string and appending another ']' produced
  // "[…] , [remote]" — a nested ARRAY element that Groq rejects with
  // "'tools.4' : value must be an object", breaking EVERY LLM turn once the
  // backend serves a non-empty external toolset. Reproduced byte-exactly.)
  String s = local.substring(0, local.length() - 1) + "," + remote.substring(1);
  // Sanity net: the result must parse as a JSON array before it reaches the
  // wire. A malformed merge must never leave the device (falls back to the
  // LOCAL tools only — an incomplete but always-valid tool list).
  JsonDocument check;
  if (JsonUtils::parse(s, check) && !check.isNull() && check.is<JsonArray>()) return s;
  LOG_E(LOG_TAG_CONV, "tools merge produced invalid JSON — using local tools only");
  return local;
}

/**
 * Execute a tool that is NOT in the local McpServer registry via the real
 * integration gateway (device-auth endpoint → validation → execution row →
 * MCP tools/call push to the external device → correlated result). Returns
 * the gateway's honest success flag; resultText holds the device-reported
 * outcome (or an honest failure reason) for the LLM's role:"tool" turn.
 */
static bool invokeExternalIntegrationTool(const String &toolName, const JsonObject &args,
                                          String &resultText) {
  // Hero's own hardware tools always start with "self.". If the model asks
  // for one that is not registered locally, fail LOCALLY (honest, unknown
  // tool) — it must never be routed to somebody else's device.
  if (toolName.startsWith("self.")) {
    resultText = String("Unknown tool: ") + toolName;
    return false;
  }
  String argsJson = "";
  if (!args.isNull()) serializeJson(args, argsJson);
  String spoken = "";
  bool success = false;
  if (!WebApiClient::invokeIntegrationTool(toolName, argsJson, spoken, success)) {
    // Gateway itself unreachable — honest failure, never a fake success.
    resultText = "The external device could not be reached.";
    return false;
  }
  resultText = spoken;  // the REAL device-reported outcome for the LLM
  return success;
}

String ConversationManager::callLlmWithTools(const String &question, uint32_t sessionId) {
  String apiKey = ConfigManager::getString(ConfigManager::KEY_AI_API_KEY, "");
  if (apiKey.length() == 0) {
    LOG_W(LOG_TAG_CONV, "callLlmWithTools: no AI API key configured");
    return "";
  }

  const bool groq = isGroqProvider();
  const char *host = groq ? GROQ_HOST : "api.openai.com";
  const char *path = groq ? "/openai/v1/chat/completions" : "/v1/chat/completions";

  String model = ConfigManager::getString(ConfigManager::KEY_AI_MODEL, "");
  if (model.length() == 0) model = groq ? GROQ_LLM_MODEL : String("gpt-4o-mini");

  String toolsJson = McpServer::serializeToolsJson();

  // Merge the owner user's EXTERNAL integration tools (dashboard devices
  // like a "Kids" room ESP32) into the same tools array. Hero's local
  // registry content is untouched — this only ADDS tools the on-device LLM
  // previously could not see at all (which is why "green light on Kids"
  // used to light Hero's OWN LED).
  if (s_remoteToolsFetchedMs == 0 ||
      millis() - s_remoteToolsFetchedMs > REMOTE_TOOLS_TTL_MS) {
    String remote = "";
    if (WebApiClient::fetchIntegrationToolsJson(remote)) {
      s_remoteToolsJson = remote;
      s_remoteToolsFetchedMs = millis();
      LOG_I(LOG_TAG_CONV, "External integration tools refreshed (%u tool entries)",
            (unsigned)remote.length());
    }
    // Fetch failure keeps the previous cached list — a temporarily offline
    // backend must NOT remove the external tools the LLM may still need.
  }
  toolsJson = mergeToolArrays(toolsJson, s_remoteToolsJson);
  if (toolsJson.length() == 0) return callLlm(question, sessionId);  // no tools at all

  // ── shared message-array builder ──────────────────────────────────────
  // messages = [system, (history user turn), user, ...tool dialog]
  // We accumulate the tool dialog in a plain String and splice it before
  // each POST — both rounds share the same prefix.
  String toolDialog = "";   // role:assistant tool_calls + role:tool entries
  String toolResultsSpoken = "";  // spoken summaries for the cap fallback

  for (int round = 1; round <= MCP_MAX_TOOL_ROUNDS; round++) {
    // Groq's gpt-oss models generate REASONING before the answer/tool_calls;
    // without reasoning_effort they can consume the whole max_tokens budget
    // and return literally NOTHING (observed live: HTTP 200 with "no content
    // and no tool_calls"). The plain-chat path already sends "low" (see
    // callGroqLlm) — mirror it here so tool rounds behave identically.
    String body = "{\"model\":\"" + jsonEscape(model) +
                  "\",\"temperature\":0.7,\"max_tokens\":" +
                  String(LLM_MAX_TOKENS) +
                  (groq ? String(",\"reasoning_effort\":\"" GROQ_LLM_REASONING "\"")
                        : String("")) +
                  ",\"tools\":" + toolsJson +
                  ",\"messages\":[";
    body += "{\"role\":\"system\",\"content\":\"" +
            jsonEscape(buildSystemPrompt()) + " " +
            jsonEscape(MCP_TOOL_RULES) + "\"}";
    String hist = getHistory();
    if (hist.length() > 0) {
      body += ",{\"role\":\"user\",\"content\":\"" +
              jsonEscape("Conversation so far:\n" + hist) + "\"}";
    }
    body += ",{\"role\":\"user\",\"content\":\"" + jsonEscape(question) + "\"}";
    body += toolDialog;
    body += "]}";

    // ── share the transport pattern with callLlm ────────────────────────
    std::unique_ptr<WiFiClientSecure> tls(new WiFiClientSecure());
    tls->setCACert(GTS_ROOT_R4_PEM);
    tls->setHandshakeTimeout(15);

    HTTPClient http;
    http.setConnectTimeout(10000);
    http.setTimeout(LLM_TIMEOUT_MS);
    if (!http.begin(*tls, String("https://") + host + path)) {
      LOG_E(LOG_TAG_CONV, "callLlmWithTools: http.begin() failed");
      return "";
    }
    http.addHeader("Authorization", "Bearer " + apiKey);
    http.addHeader("Content-Type", "application/json");
    http.setReuse(false);

    unsigned long toolsLlmT0 = millis();
    int code = http.POST((uint8_t *)body.c_str(), body.length());
    LOG_I(LOG_TAG_CONV, "[%lu] LLM-tools round %d: HTTP %d in %lu ms (%u bytes request)",
          (unsigned long)sessionId, round, code, (unsigned long)(millis() - toolsLlmT0),
          (unsigned)body.length());
    if (code != 200) {
      String err = (code > 0) ? http.getString() : String("");
      if (err.length() > 160) err = err.substring(0, 160);
      LOG_E(LOG_TAG_CONV, "[%lu] callLlmWithTools: HTTP %d %s", (unsigned long)sessionId, code, err.c_str());
      http.end();
      return "";
    }
    String resp = http.getString();
    http.end();
    LOG_I(LOG_TAG_CONV, "[%lu] LLM-tools round %d: response received (%u bytes)",
          (unsigned long)sessionId, round, (unsigned)resp.length());

    // ── parse (ArduinoJson — tool_calls needs a real parser) ─────────────
    JsonDocument doc;
    DeserializationError perr = deserializeJson(doc, resp);
    if (perr) {
      LOG_E(LOG_TAG_CONV, "[%lu] callLlmWithTools: JSON parse failed (%s)",
            (unsigned long)sessionId, perr.c_str());
      return "";
    }
    if (doc["error"]["message"].is<const char *>()) {
      LOG_E(LOG_TAG_CONV, "[%lu] LLM error: %s", (unsigned long)sessionId,
            (const char *)doc["error"]["message"]);
      return "";
    }
    const char *finishReason = doc["choices"][0]["finish_reason"] | "unknown";
    LOG_I(LOG_TAG_CONV, "[%lu] LLM-tools round %d finish_reason=%s",
          (unsigned long)sessionId, round, finishReason);
    JsonObject msg = doc["choices"][0]["message"];

    // Case A: plain answer — the ordinary turn returns immediately.
    const char *content = msg["content"] | "";
    if (strlen(content) > 0) {
      String answer = String(content);
      answer.trim();
      LOG_I(LOG_TAG_CONV, "[%lu] LLM-tools: plain answer (%u chars), finish_reason=%s",
            (unsigned long)sessionId, (unsigned)answer.length(), finishReason);
      // Token-limit handling for the spoken plain answer, same as the direct
      // call path (tool-result rounds keep their JSON verbatim — never clipped).
      return handleLLMCompletionLimit(answer, finishReason, sessionId);
    }

    // Case B: the model wants to run custom hardware.
    JsonArray toolCalls = msg["tool_calls"].as<JsonArray>();
    if (toolCalls.isNull() || toolCalls.size() == 0) {
      LOG_W(LOG_TAG_CONV, "[%lu] LLM-tools: no content and no tool_calls",
            (unsigned long)sessionId);
      return "";
    }

    // Append the assistant tool_calls turn VERBATIM (the API requires the
    // full structure echoed back so tool_call_id lines up). tool_call_id is
    // an opaque server-generated token we must not modify.
    String assistantTurn;
    serializeJson(msg, assistantTurn);  // ArduinoJson v7 signature: (source, dest)
    toolDialog += String(",") + assistantTurn;

    // Execute each tool locally and append one role:"tool" entry per call.
    for (JsonObject call : toolCalls) {
      const char *callId = call["id"] | "";
      JsonObject fn = call["function"];
      const char *toolName = fn["name"] | "";
      const char *rawArgs = fn["arguments"] | "";

      JsonDocument argsDoc;
      DeserializationError aerr = deserializeJson(argsDoc, rawArgs);
      JsonObject args = argsDoc.as<JsonObject>();
      if (aerr || args.isNull()) {
        LOG_W(LOG_TAG_CONV, "Tool '%s' args parse failed (%s)", toolName,
              aerr.c_str());
      }

      String resultText;
      bool ok;
      if (McpServer::hasTool(toolName)) {
        // LOCAL hardware tool — the internal MCP implementation, preserved
        // EXACTLY as before (same name check, same handler, same result).
        ok = McpServer::invokeTool(toolName, args, resultText);
        LOG_I(LOG_TAG_CONV, "Tool '%s' routed LOCALLY → %s : %s", toolName,
              ok ? "ok" : "fail", resultText.c_str());
      } else {
        // EXTERNAL integration tool — the gateway routes it to the real
        // dashboard-registered device (e.g. the Kids room ESP32).
        LOG_I(LOG_TAG_CONV, "Tool '%s' routed EXTERNALLY via gateway", toolName);
        ok = invokeExternalIntegrationTool(String(toolName), args, resultText);
      }

      toolDialog += String(", {\"role\":\"tool\",\"tool_call_id\":\"") +
                    jsonEscape(callId) + "\",\"content\":\"" +
                    jsonEscape(ok ? resultText : String("error: ") + resultText) +
                    "\"}";
      if (toolResultsSpoken.length() > 0) toolResultsSpoken += ". ";
      toolResultsSpoken += resultText;
    }
    // Loop continues with the extended dialog; round 2 should produce the
    // spoken answer. If it tool-calls AGAIN we hit the cap below.
  }

  // Cap reached: hand the child a tool-result summary instead of silence.
  LOG_W(LOG_TAG_CONV, "[%lu] Tool loop cap reached — returning tool results verbatim",
        (unsigned long)sessionId);
  return toolResultsSpoken;
}

String ConversationManager::callLlm(const String &question, uint32_t sessionId) {
  String apiKey = ConfigManager::getString(ConfigManager::KEY_AI_API_KEY, "");
  if (apiKey.length() == 0) {
    LOG_W(LOG_TAG_CONV, "callLlm: no AI API key configured");
    return "";
  }

  String body = "{\"model\":\"gpt-4o-mini\",\"temperature\":0.7,\"max_tokens\":";
  body += String(LLM_MAX_TOKENS) + ",\"messages\":[";
  body += "{\"role\":\"system\",\"content\":\"" + jsonEscape(buildSystemPrompt()) + "\"}";
  String hist = getHistory();
  if (hist.length() > 0) {
    body += ",{\"role\":\"user\",\"content\":\"" +
            jsonEscape("Conversation so far:\n" + hist) + "\"}";
  }
  body += ",{\"role\":\"user\",\"content\":\"" + jsonEscape(question) + "\"}]}";

  std::unique_ptr<WiFiClientSecure> tls(new WiFiClientSecure());
  // Validation ON — pinned to the GTS Root R4 that signs api.openai.com
  // (same policy as the STT fallback and AiMediaMatcher).
  tls->setCACert(GTS_ROOT_R4_PEM);
  tls->setHandshakeTimeout(15);

  HTTPClient http;
  http.setConnectTimeout(10000);
  http.setTimeout(LLM_TIMEOUT_MS);
  if (!http.begin(*tls, "https://api.openai.com/v1/chat/completions")) {
    LOG_E(LOG_TAG_CONV, "callLlm: http.begin() failed");
    return "";
  }
  http.addHeader("Authorization", "Bearer " + apiKey);
  http.addHeader("Content-Type", "application/json");

  http.setReuse(false);  // Connection: close — server EOF cleanly ends any read
  LOG_I(LOG_TAG_CONV, "[%lu] LLM request started (%u bytes)",
        (unsigned long)sessionId, (unsigned)body.length());
  int code = http.POST((uint8_t *)body.c_str(), body.length());
  LOG_I(LOG_TAG_CONV, "[%lu] LLM HTTP %d", (unsigned long)sessionId, code);
  if (code != 200) {
    String err = (code > 0) ? http.getString() : String("");
    if (err.length() > 160) err = err.substring(0, 160);
    LOG_E(LOG_TAG_CONV, "[%lu] callLlm: HTTP %d %s", (unsigned long)sessionId, code, err.c_str());
    http.end();
    return "";
  }
  String resp = http.getString();
  http.end();
  LOG_I(LOG_TAG_CONV, "[%lu] LLM response received (%u bytes)",
        (unsigned long)sessionId, (unsigned)resp.length());

  // Extract the assistant message content, honoring \" escapes (same parser
  // contract as AiMediaMatcher::directLlmChat).
  int cIdx = resp.indexOf("\"content\"");
  if (cIdx < 0) {
    LOG_E(LOG_TAG_CONV, "callLlm: response missing 'content'");
    return "";
  }
  int colon = resp.indexOf(':', cIdx);
  int qs = resp.indexOf('"', colon + 1);
  if (colon < 0 || qs < 0) return "";
  String content;
  for (int i = qs + 1; i < (int)resp.length(); i++) {
    char c = resp[i];
    if (c == '\\' && i + 1 < (int)resp.length()) {
      char n = resp[i + 1];
      if (n == '"' || n == '\\' || n == '/') { content += n; i++; continue; }
      if (n == 'n') { content += '\n'; i++; continue; }
      content += c;
      continue;
    }
    if (c == '"') break;
    content += c;
  }
  content.trim();

  // finish_reason / token-limit handling (OpenAI path): a generation cut at
  // max_tokens must not be spoken as if it were complete — keep complete
  // sentences and state it explicitly (mirrors callGroqLlm).
  {
    JsonDocument finDoc;
    if (deserializeJson(finDoc, resp) == DeserializationError::Ok) {
      const char *finishReason = finDoc["choices"][0]["finish_reason"] | "unknown";
      LOG_I(LOG_TAG_CONV, "[%lu] LLM finish_reason=%s",
            (unsigned long)sessionId, finishReason);
      return handleLLMCompletionLimit(content, finishReason, sessionId);
    }
  }
  LOG_I(LOG_TAG_CONV, "[%lu] LLM finish_reason=unavailable (JSON parse failed)",
        (unsigned long)sessionId);
  return content;
}

// ─── TTS (direct OpenAI /v1/audio/speech) ──────────────────────────────
// The device already calls OpenAI audio APIs directly for STT (the working
// field fallback). This is the same pattern for the speak direction: POST
// JSON, stream the binary WAV response straight to /sdcard/tts/answer.wav.
// The file is OVERWRITTEN each turn ("w" mode) — one fixed name, no cleanup,
// no unbounded growth. 24 kHz mono 16-bit PCM plays through the existing
// AudioManager WAV path, which reconfigures I²S per file.

String ConversationManager::synthesizeSpeechDirect(const String &text,
                                                   const volatile bool &cancelToken,
                                                   uint32_t sessionId) {
  String apiKey = ConfigManager::getString(ConfigManager::KEY_AI_API_KEY, "");
  if (apiKey.length() == 0) {
    LOG_W(LOG_TAG_CONV, "TTS: no AI API key configured");
    return "";
  }
  if (!SDManager::isMounted()) {
    LOG_W(LOG_TAG_CONV, "TTS: SD card not mounted");
    return "";
  }

  String body = "{\"model\":\"" + String(TTS_MODEL) +
                "\",\"voice\":\"" + String(TTS_VOICE) +
                "\",\"input\":\"" + jsonEscape(text) +
                "\",\"response_format\":\"wav\"}";

  String ttsPath = "/sdcard/tts/answer.wav";
  String normalized = SDManager::normalizePath(ttsPath);
  SDManager::mkdir("/sdcard/tts");

  LOG_I(LOG_TAG_CONV, "[%lu] TTS request started: text=%u chars",
        (unsigned long)sessionId, (unsigned)text.length());
  static uint8_t buf[4096];  // off-stack, reused across attempts
  for (int attempt = 1; attempt <= TTS_MAX_ATTEMPTS; attempt++) {
    std::unique_ptr<WiFiClientSecure> tls(new WiFiClientSecure());
    // Validation ON — pinned GTS Root R4 (signs api.openai.com).
    tls->setCACert(GTS_ROOT_R4_PEM);
    tls->setHandshakeTimeout(15);

    HTTPClient http;
    http.setConnectTimeout(10000);
    http.setTimeout(TTS_TIMEOUT_MS);
    if (!http.begin(*tls, "https://api.openai.com/v1/audio/speech")) {
      LOG_E(LOG_TAG_CONV, "TTS: http.begin() failed");
      return "";
    }
    // The binary body is streamed via getStreamPtr(), which BYPASSES
    // HTTPClient's chunked transfer-encoding decoder — with HTTP/1.1 the
    // chunk framing (hex sizes + CRLF) lands in the WAV file verbatim
    // ("WAV: not RIFF" in the field). HTTP/1.0 forbids chunked encoding: the
    // server sends the raw body and closes the connection, which also
    // terminates the stream loop naturally (EOF, no lingering keep-alive
    // socket — the companion fix to the THINKING hang).
    http.useHTTP10(true);
    http.setReuse(false);
    http.addHeader("Authorization", "Bearer " + apiKey);
    http.addHeader("Content-Type", "application/json");

    int code = http.POST((uint8_t *)body.c_str(), body.length());
    const int responseContentLength = http.getSize();
    LOG_I(LOG_TAG_CONV, "[%lu] TTS: HTTP %d (attempt %d)",
          (unsigned long)sessionId, code, attempt);
    if (code != 200) {
      String err = (code > 0) ? http.getString() : String("");
      if (err.length() > 160) err = err.substring(0, 160);
      LOG_E(LOG_TAG_CONV, "[%lu] TTS: HTTP %d (attempt %d) %s",
            (unsigned long)sessionId, code, attempt, err.c_str());
      http.end();
      if (attempt < TTS_MAX_ATTEMPTS) {
        vTaskDelay(pdMS_TO_TICKS(500));  // brief backoff before the retry
        continue;
      }
      return "";
    }

    // Stream the response body straight to SD (no full-file RAM copy).
    File file = SD_MMC.open(normalized, "w");
    if (!file) {
      LOG_E(LOG_TAG_CONV, "TTS: cannot create %s", ttsPath.c_str());
      http.end();
      return "";
    }

    // len == -1 means no Content-Length. With useHTTP10(true) +
    // setReuse(false) this is an EOF-delimited body: the server sends the
    // full body then closes, so the loop exits naturally when connected()
    // drops. (Under HTTP/1.1 the same -1 meant chunked framing that
    // getStreamPtr() passes through raw — corrupting the WAV — plus a
    // keep-alive socket that hung this loop forever: the field bugs.)
    // The stall guard below remains as a bounded backstop either way.
    LOG_I(LOG_TAG_CONV, "TTS: streaming response to %s (HTTP %d, content-length=%d)",
          ttsPath.c_str(), code, responseContentLength);

    int len = http.getSize();
    WiFiClient *stream = http.getStreamPtr();
    size_t totalWritten = 0;
    unsigned long lastDataMs = millis();
    bool stalled = false;
    // First 44 bytes of the body: the WAV header, checked after the loop to
    // prove the download is complete when there is no Content-Length (len==-1).
    uint8_t wavHeader[44];
    size_t headerCopied = 0;
    // Keep reading while bytes are still buffered even after the server closed
    // the socket (EOF-delimited body under HTTP/1.0): `connected()` going false
    // must not discard the unread tail of the WAV.
    while ((http.connected() || stream->available() > 0) && (len > 0 || len == -1)) {
      if (cancelToken) {
        // BOOT pressed mid-synthesis: abort and discard the partial WAV.
        file.close();
        SD_MMC.remove(normalized);
        http.end();
        LOG_I(LOG_TAG_CONV, "TTS: cancelled mid-stream");
        return "";
      }
      size_t avail = stream->available();
      if (avail) {
        int readLen = stream->readBytes(buf, min(avail, sizeof(buf)));
        size_t fileWritten = readLen > 0 ? file.write(buf, (size_t)readLen) : 0;
        if (fileWritten != (size_t)readLen) {
          LOG_E(LOG_TAG_CONV, "[%lu] TTS SD write failed (%u/%u bytes, attempt %d)",
                (unsigned long)sessionId, (unsigned)fileWritten, (unsigned)readLen, attempt);
          stalled = true;
          break;
        }
        if (headerCopied < sizeof(wavHeader) && readLen > 0) {
          size_t room = sizeof(wavHeader) - headerCopied;
          size_t take = ((size_t)readLen < room) ? (size_t)readLen : room;
          memcpy(wavHeader + headerCopied, buf, take);
          headerCopied += take;
        }
        totalWritten += readLen;
        if (len > 0) len -= readLen;
        lastDataMs = millis();
      } else {
        if (millis() - lastDataMs > TTS_STALL_TIMEOUT_MS) {
          stalled = true;
          LOG_E(LOG_TAG_CONV, "[%lu] TTS: stream stalled %ums after %u bytes (attempt %d) — aborting",
                (unsigned long)sessionId, (unsigned)TTS_STALL_TIMEOUT_MS,
                (unsigned)totalWritten, attempt);
          break;  // fall through to the min-size check (retries if tiny)
        }
        vTaskDelay(pdMS_TO_TICKS(10));
      }
    }
    file.flush();
    const size_t fileSizeBeforeClose = file.size();
    file.close();
    http.end();
    const char *downloadError = stalled ? "stream/write failure" :
                                ((len > 0) ? "premature EOF" : "none");
    LOG_I(LOG_TAG_CONV, "[%lu] TTS response complete: HTTP %d, content-length=%d, received=%u, SD file=%u, error=%s",
          (unsigned long)sessionId, code, responseContentLength, (unsigned)totalWritten,
          (unsigned)fileSizeBeforeClose, downloadError);

    // A streamed WAV (no Content-Length) carries the "unknown length"
    // placeholder 0xFFFFFFFF in the RIFF/data chunk sizes. The bytes on disk
    // are whatever was received: patch both sizes with the actual file size so
    // playWavFile() plays the audio instead of rejecting it as truncated
    // (identical fix to the SpeechManager Groq TTS path, which made reminders
    // speak). NOTE: with a placeholder header the declaredShort check below
    // cannot prove completeness — a mid-stream connection drop still yields a
    // (possibly partial) playable file, which is why the Groq path streams
    // chunks directly instead of saving first.
    if (headerCopied >= sizeof(wavHeader) &&
        memcmp(wavHeader, "RIFF", 4) == 0 &&
        memcmp(wavHeader + 8, "WAVE", 4) == 0 &&
        memcmp(wavHeader + 36, "data", 4) == 0) {
      const uint32_t declaredHeaderData = (uint32_t)wavHeader[40] |
                                          ((uint32_t)wavHeader[41] << 8) |
                                          ((uint32_t)wavHeader[42] << 16) |
                                          ((uint32_t)wavHeader[43] << 24);
      if (declaredHeaderData == 0xFFFFFFFFu || declaredHeaderData == 0) {
        File patch = SD_MMC.open(normalized, "r+");
        if (patch) {
          const size_t diskSize = patch.size();
          if (diskSize >= sizeof(wavHeader)) {
            const uint32_t realData = (uint32_t)(diskSize - sizeof(wavHeader));
            const uint32_t realRiff = (uint32_t)(diskSize - 8);
            uint8_t tmp[4];
            memcpy(tmp, &realRiff, 4);
            patch.seek(4);
            patch.write(tmp, 4);
            memcpy(tmp, &realData, 4);
            patch.seek(40);
            patch.write(tmp, 4);
            patch.flush();
            LOG_I(LOG_TAG_CONV, "[%lu] TTS: patched streamed WAV header (%u data bytes)",
                  (unsigned long)sessionId, (unsigned)realData);
          }
          patch.close();
        }
      }
    }

    // Completeness for an EOF-delimited body (len == -1): the loop above has no
    // length to check against, so a body cut short by a stall used to be
    // ACCEPTED and its truncated WAV played half a reply (the mid-reply
    // cutoff — this path had no completeness check at all). The WAV header
    // states its own size, so compare it with what was actually written. A
    // placeholder size (0 / 0xFFFFFFFF) is not trusted.
    bool declaredShort = false;
    if (headerCopied >= sizeof(wavHeader) &&
        memcmp(wavHeader, "RIFF", 4) == 0 &&
        memcmp(wavHeader + 8, "WAVE", 4) == 0 &&
        memcmp(wavHeader + 36, "data", 4) == 0) {
      uint32_t declaredData = (uint32_t)wavHeader[40] |
                              ((uint32_t)wavHeader[41] << 8) |
                              ((uint32_t)wavHeader[42] << 16) |
                              ((uint32_t)wavHeader[43] << 24);
      if (declaredData > 0 && declaredData != 0xFFFFFFFFu &&
          declaredData < (100u * 1024u * 1024u)) {
        uint64_t expected = (uint64_t)sizeof(wavHeader) + (uint64_t)declaredData;
        // The file may have harmless trailing bytes, but it must contain all
        // bytes declared by both the canonical 44-byte WAV header and data size.
        if (expected > (uint64_t)totalWritten) declaredShort = true;
      }
    }

    if (len > 0 || declaredShort || stalled || fileSizeBeforeClose != totalWritten ||
        headerCopied < sizeof(wavHeader)) {
      // The loop exited before the full body arrived (or the WAV header states
      // that bytes are missing). The file would be truncated; treat it like
      // any other failed attempt (discard + retry) instead of playing half a
      // reply and reporting a successful turn.
      LOG_E(LOG_TAG_CONV,
            "[%lu] TTS: incomplete download (%u bytes, SD=%u, len=%d, stalled=%d, headerShort=%d, attempt %d) — discarding",
            (unsigned long)sessionId, (unsigned)totalWritten, (unsigned)fileSizeBeforeClose, len,
            (int)stalled, (int)declaredShort, attempt);
      SD_MMC.remove(normalized);
      if (attempt < TTS_MAX_ATTEMPTS) {
        vTaskDelay(pdMS_TO_TICKS(500));
        continue;
      }
      return "";
    }

    // Re-open the finalized file read-only and verify its actual size before
    // AudioManager is allowed to consume it.
    File verify = SD_MMC.open(normalized, "r");
    size_t verifiedSize = verify ? verify.size() : 0;
    if (verify) verify.close();
    if (verifiedSize != totalWritten) {
      LOG_E(LOG_TAG_CONV, "[%lu] TTS finalized WAV unreadable/short (%u/%u bytes)",
            (unsigned long)sessionId, (unsigned)verifiedSize, (unsigned)totalWritten);
      SD_MMC.remove(normalized);
      if (attempt < TTS_MAX_ATTEMPTS) continue;
      return "";
    }
    if (totalWritten < TTS_MIN_WAV_BYTES) {
      LOG_E(LOG_TAG_CONV, "[%lu] TTS: implausibly small file (%u bytes, attempt %d) — discarding",
            (unsigned long)sessionId, (unsigned)totalWritten, attempt);
      SD_MMC.remove(normalized);
      if (attempt < TTS_MAX_ATTEMPTS) continue;
      return "";
    }

    LOG_I(LOG_TAG_CONV, "[%lu] TTS audio file finalized: %s (%u bytes, verified=%u)",
          (unsigned long)sessionId, ttsPath.c_str(), (unsigned)totalWritten, (unsigned)verifiedSize);
    return ttsPath;
  }
  return "";  // attempts exhausted (handled inside the loop)
}

// ─── Fallback ────────────────────────────────────────────────────────────────

String ConversationManager::fallbackResponse() {
  return String(PIPELINE_FAIL_RESPONSE);
}

// ─── Bounded history ─────────────────────────────────────────────────────────

void ConversationManager::rememberExchange(const String &utterance, const String &answer) {
  // Keep the latest exchanges, newest at the end, within a hard byte budget.
  // The assistant's answer is included so follow-up questions ("how many
  // people live there?") reach the LLM with real context.
  s_history += "User: " + utterance + "\n";
  s_history += "Assistant: " + answer + "\n";
  while (s_history.length() > (unsigned)CONVERSATION_HISTORY_MAX_BYTES) {
    int nl = s_history.indexOf('\n');
    if (nl < 0) {
      s_history = "";
      break;
    }
    s_history = s_history.substring(nl + 1);
  }
}

String ConversationManager::getHistory() {
  return s_history;
}
