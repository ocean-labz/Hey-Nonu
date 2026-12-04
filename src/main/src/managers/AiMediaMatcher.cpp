/**
 * AiMediaMatcher.cpp — AI-assisted media selection (Stage 2 of hybrid matcher).
 * See: docs/FIRMWARE_DESIGN.md §4.9 (VoiceCommandManager)
 *
 * Sends the spoken query + the SD-card media list + the device's OpenAI key
 * to the AI Bridge POST /select-media endpoint, which forwards them to the
 * OpenAI-compatible LLM and returns the single best-matching filename.
 */
#include "AiMediaMatcher.h"
#include "ConfigManager.h"
#include "src/config/defaults.h"
#include "src/utils/logger.h"
#include "src/utils/string_utils.h"
#include "src/utils/mdns_resolver.h"

#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <memory>
#include "src/assets/gts_root_r4.h"

// AI Bridge /select-media request timeout (ms). The LLM call can take a few
// seconds, so we allow up to 20 s.
static const uint32_t SELECT_MEDIA_TIMEOUT_MS = 20000;

// ─── Direct-to-OpenAI LLM fallback (bridgeless deployments) ──────────────────
// When the LAN AI-bridge (/select-media) is unreachable, ask OpenAI's chat
// completions API directly with the same device API key the bridge would
// have used. The prompt mirrors the bridge's contract: pick the single
// best-matching title from the SD media list for the spoken query, or NONE.
static String jsonEscape(const String &s) {
  String out;
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '"' || c == '\\') { out += '\\'; out += c; }
    else if ((unsigned char)c >= 0x20) out += c;  // drop control chars; UTF-8 passes through
  }
  return out;
}

// Call chat completions and return the assistant reply ("" on failure).
// Host/model follow the configured AI provider: "groq" → api.groq.com
// (openai/v1/chat/completions, openai/gpt-oss-120b — the same pinned GTS
// Root R4 signs it), anything else → api.openai.com (gpt-4o-mini).
static String directLlmChat(const String &systemPrompt, const String &userPrompt,
                            const String &apiKey) {
  String provider = ConfigManager::getString(ConfigManager::KEY_AI_PROVIDER, "local");
  provider.trim();
  provider.toLowerCase();

  String model;
  const char *host;
  const char *path;
  String body;
  if (provider == "groq") {
    model = ConfigManager::getString(ConfigManager::KEY_AI_MODEL, GROQ_LLM_MODEL);
    if (model.length() == 0) model = GROQ_LLM_MODEL;
    host = GROQ_HOST;
    path = "/openai/v1/chat/completions";
    // reasoning_effort=low (tested reference): gpt-oss reasoning burns time
    // this one-line matcher doesn't need. OpenAI's gpt-4o-mini must NOT get
    // this field (it 400s), so it stays in the groq branch only.
    body = "{\"model\":\"" + jsonEscape(model) +
           "\",\"temperature\":0,\"reasoning_effort\":\"" GROQ_LLM_REASONING "\",\"messages\":[";
  } else {
    model = "gpt-4o-mini";
    host = "api.openai.com";
    path = "/v1/chat/completions";
    body = "{\"model\":\"" + jsonEscape(model) + "\",\"temperature\":0,\"messages\":[";
  }

  body += "{\"role\":\"system\",\"content\":\"" + jsonEscape(systemPrompt) + "\"},";
  body += "{\"role\":\"user\",\"content\":\"" + jsonEscape(userPrompt) + "\"}]}";

  std::unique_ptr<WiFiClientSecure> tls(new WiFiClientSecure());
  // Validation ON — pinned to the GTS Root R4 that signs both
  // api.openai.com and api.groq.com.
  tls->setCACert(GTS_ROOT_R4_PEM);
  tls->setHandshakeTimeout(15);

  HTTPClient http;
  http.setConnectTimeout(10000);
  http.setTimeout(20000);  // the LLM call can take a few seconds
  if (!http.begin(*tls, String("https://") + host + path)) {
    LOG_E(LOG_TAG_AI, "directLlm: http.begin() failed");
    return "";
  }
  http.addHeader("Authorization", "Bearer " + apiKey);
  http.addHeader("Content-Type", "application/json");

  int code = http.POST((uint8_t *)body.c_str(), body.length());
  if (code != 200) {
    String err = (code > 0) ? http.getString() : String("");
    if (err.length() > 160) err = err.substring(0, 160);
    LOG_E(LOG_TAG_AI, "directLlm: HTTP %d %s", code, err.c_str());
    http.end();
    return "";
  }
  String resp = http.getString();
  http.end();

  // Extract the assistant message content, honoring \\" escapes.
  int cIdx = resp.indexOf("\"content\"");
  if (cIdx < 0) {
    LOG_E(LOG_TAG_AI, "directLlm: response missing 'content'");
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
  return StringUtils::trim(content);
}

// Ask the LLM directly to pick a title, then validate against the live index.
static const MediaEntry *matchFromDirectLlm(const String &query,
                                            const std::vector<MediaEntry> &media,
                                            const String &apiKey) {
  String list;
  for (const auto &entry : media) {
    list += "- " + entry.name + "\n";
  }
  String sys = "You match a child's spoken request to one media file title from "
               "a list. Reply with EXACTLY one line: the best matching title from "
               "the list, or the word NONE if nothing is reasonably close. No "
               "explanation, no quotes.";
  String user = "Request: " + query + "\nTitles:\n" + list;

  String name = directLlmChat(sys, user, apiKey);
  if (name.length() == 0 || name.equalsIgnoreCase("NONE")) {
    LOG_I(LOG_TAG_AI, "directLlm: no match for '%s'", query.c_str());
    return nullptr;
  }

  // Defensive: constrain the LLM's answer to the live SD index (same policy
  // as the bridge path below), so a stale answer can never play a missing file.
  const MediaEntry *match = SDManager::findMedia(name);
  if (match == nullptr) {
    LOG_W(LOG_TAG_AI, "directLlm: answer '%s' not in SD index", name.c_str());
    return nullptr;
  }
  LOG_I(LOG_TAG_AI, "directLlm matched: '%s' -> '%s'", query.c_str(), match->path.c_str());
  return match;
}

const MediaEntry *AiMediaMatcher::selectMedia(const String &query, String &outName) {
  outName = "";

  String trimmed = StringUtils::trim(query);
  if (trimmed.length() == 0) {
    LOG_W(LOG_TAG_AI, "selectMedia: empty query");
    return nullptr;
  }

  // Need an API key for the LLM call. The device fetches this from the
  // backend /device/ai-config endpoint (the parent's saved OpenAI key).
  String apiKey = ConfigManager::getString(ConfigManager::KEY_AI_API_KEY, "");
  if (apiKey.length() == 0) {
    LOG_W(LOG_TAG_AI, "selectMedia: no AI API key configured — skipping LLM match");
    return nullptr;
  }

  // Build the media list from the current SD index.
  const std::vector<MediaEntry> &media = SDManager::getMediaIndex();
  if (media.empty()) {
    LOG_W(LOG_TAG_AI, "selectMedia: SD media index is empty");
    return nullptr;
  }

  String aiEndpoint = ConfigManager::getString(
    ConfigManager::KEY_AI_ENDPOINT, DEFAULT_AI_ENDPOINT);
  String url = MdnsResolver::resolveUrl(aiEndpoint + "/select-media");

  String body = buildRequestBody(trimmed, media, apiKey);
  if (body.length() == 0) {
    LOG_E(LOG_TAG_AI, "selectMedia: failed to build request body");
    return nullptr;
  }

  LOG_I(LOG_TAG_AI, "AI media select: query='%s' media=%u -> %s",
    trimmed.c_str(), (unsigned)media.size(), url.c_str());

  HTTPClient http;
  if (!http.begin(url)) {
    LOG_E(LOG_TAG_AI, "selectMedia: HTTP begin failed for %s", url.c_str());
    return nullptr;
  }
  http.setTimeout(SELECT_MEDIA_TIMEOUT_MS);
  http.addHeader("Content-Type", "application/json");

  int code = http.POST((uint8_t *)body.c_str(), body.length());

  // Self-healing fallback: if the AI Bridge is unreachable (connection-level
  // error, code <= 0) and we're not already using the compiled default
  // endpoint, switch to DEFAULT_AI_ENDPOINT, persist it, and retry.
  if (code <= 0 && aiEndpoint != String(DEFAULT_AI_ENDPOINT)) {
    http.end();
    LOG_W(LOG_TAG_AI, "selectMedia: %s unreachable (code %d), falling back to %s",
      aiEndpoint.c_str(), code, DEFAULT_AI_ENDPOINT);
    aiEndpoint = DEFAULT_AI_ENDPOINT;
    ConfigManager::setString(ConfigManager::KEY_AI_ENDPOINT, aiEndpoint);
    url = aiEndpoint + "/select-media";
    if (!http.begin(url)) {
      LOG_E(LOG_TAG_AI, "selectMedia retry: HTTP begin failed for %s", url.c_str());
      return nullptr;
    }
    http.setTimeout(SELECT_MEDIA_TIMEOUT_MS);
    http.addHeader("Content-Type", "application/json");
    code = http.POST((uint8_t *)body.c_str(), body.length());
  }

  if (code <= 0) {
    LOG_E(LOG_TAG_AI, "selectMedia: HTTP error: %d", code);
    http.end();
    // LAN AI-bridge unreachable (bridgeless production deployments) — ask
    // OpenAI directly with the same device API key.
    const MediaEntry *direct = matchFromDirectLlm(trimmed, media, apiKey);
    if (direct != nullptr) {
      outName = direct->name;
    }
    return direct;
  }
  if (code != 200) {
    LOG_E(LOG_TAG_AI, "selectMedia: HTTP status %d", code);
    http.end();
    return nullptr;
  }

  String resp = http.getString();
  http.end();

  // Parse { "name": "<filename>" }
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, resp);
  if (err) {
    LOG_E(LOG_TAG_AI, "selectMedia: JSON parse error: %s", err.c_str());
    return nullptr;
  }

  String name = doc["name"] | "";
  if (name.length() == 0) {
    LOG_I(LOG_TAG_AI, "selectMedia: LLM returned no match for '%s'", trimmed.c_str());
    return nullptr;
  }

  // Defensive: the AI Bridge already constrains the answer to the provided
  // list, but we double-check against the live SD index so a stale or
  // tampered response can never play a non-existent file.
  const MediaEntry *match = SDManager::findMedia(name);
  if (match == nullptr) {
    LOG_W(LOG_TAG_AI, "selectMedia: LLM answer '%s' not in SD index", name.c_str());
    return nullptr;
  }

  outName = name;
  LOG_I(LOG_TAG_AI, "AI matched: '%s' -> '%s'", trimmed.c_str(), match->path.c_str());
  return match;
}

String AiMediaMatcher::selectMediaName(const String &query) {
  String name;
  selectMedia(query, name);
  return name;
}

String AiMediaMatcher::buildRequestBody(const String &query,
                                        const std::vector<MediaEntry> &media,
                                        const String &apiKey) {
  JsonDocument doc;
  doc["query"] = query;
  doc["apiKey"] = apiKey;

  // Default OpenAI base URL. The AI Bridge can be pointed at any
  // OpenAI-compatible endpoint (e.g. Azure, local LM Studio) by changing
  // this default or by having the bridge read it from the request.
  doc["baseUrl"] = "https://api.openai.com/v1";
  doc["model"] = "gpt-4o-mini";

  // Build the media array from the SD index names. We send the display
  // name (extension stripped) so the LLM sees clean titles like
  // "Dream English Lets Count 1 to 1001" rather than the full path.
  JsonArray mediaArr = doc["media"].to<JsonArray>();
  for (const auto &entry : media) {
    mediaArr.add(entry.name);
  }

  String out;
  serializeJson(doc, out);
  return out;
}
