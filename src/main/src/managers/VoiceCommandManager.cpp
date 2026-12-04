/**
 * VoiceCommandManager.cpp — Intent parsing from STT text.
 * See: docs/FIRMWARE_DESIGN.md §4.9
 *
 * Hybrid media matching:
 *   Stage 1 (fast, local): exact + token-based + fuzzy match on the SD index.
 *   Stage 2 (AI-assisted): if Stage 1 finds no confident match, ask the LLM
 *   (via AiMediaMatcher -> AI Bridge /select-media) to pick the best file
 *   from the SD list. This handles spelling differences, partial names, and
 *   natural-language phrasing that defeat string matching.
 */
#include "VoiceCommandManager.h"
#include "SDManager.h"
#include "AiMediaMatcher.h"
#include "src/utils/string_utils.h"
#include "src/utils/logger.h"

#include <vector>   // schedule time tokenizer (TokInfo)
#include <ctype.h>  // isdigit

// ─── Numeric extraction helpers ────────────────────────────────────────────
// Support "set volume 50" / "brightness to 40" style commands: pull the first
// digit run out of the utterance. Word numbers ("half", "a bit") are not
// handled — those fall through to the AI conversation path instead.

// STT engines return conversational text — "please set the volume to 100%.",
// "hey nonu, can you turn the brightness down" — not terse commands. Strip
// trailing punctuation and politeness/filler words so the keyword checks in
// parse() see the command core.
static String normalizeCommand(String s) {
  // Trim trailing punctuation (Whisper adds sentence periods).
  while (s.length() > 0) {
    char last = s.charAt(s.length() - 1);
    bool isPunct = (last == '.' || last == ',' || last == '!' ||
                    last == '?' || last == ';' || last == ':');
    if (!isPunct) break;
    s.remove(s.length() - 1);
  }
  // Strip common filler tokens (word-boundary checked, so "a" inside
  // "play abc" is never touched).
  static const char *fillers[] = {
    "hey nonu", "nonu", "please", "can you", "could you", "would you",
    "kindly", "for me", "now", "the", "a", nullptr
  };
  for (int i = 0; fillers[i]; i++) {
    const char *f = fillers[i];
    int flen = strlen(f);
    int idx;
    while ((idx = s.indexOf(f)) >= 0) {
      bool startOk = (idx == 0) || (s.charAt(idx - 1) == ' ');
      int end = idx + flen;
      // End boundary also accepts punctuation so "hey nonu," still strips
      // (the leftover comma is cleaned by the leading-punct pass below).
      char endCh = (end < (int)s.length()) ? s.charAt(end) : ' ';
      bool endOk = (endCh == ' ') || (endCh == ',') || (endCh == '.') ||
                   (endCh == '!') || (endCh == '?');
      if (!startOk || !endOk) break;
      s.remove(idx, flen);
      s.replace("  ", " ");
      s.trim();
    }
  }
  // Strip leading punctuation left over after filler removal
  // (", turn it up" → "turn it up").
  while (s.length() > 0) {
    char first = s.charAt(0);
    bool isPunct = (first == '.' || first == ',' || first == '!' ||
                    first == '?' || first == ';' || first == ':');
    if (!isPunct) break;
    s.remove(0, 1);
    s.trim();
  }
  return s;
}

static bool containsDigit(const String &s) {
  for (unsigned int i = 0; i < s.length(); i++) {
    char c = s.charAt(i);
    if (c >= '0' && c <= '9') return true;
  }
  return false;
}

static int extractLeadingNumber(const String &s) {
  int start = -1;
  for (unsigned int i = 0; i <= s.length(); i++) {
    bool digit = (i < s.length()) && (s.charAt(i) >= '0' && s.charAt(i) <= '9');
    if (digit && start < 0) {
      start = i;
    } else if (!digit && start >= 0) {
      return s.substring(start, i).toInt();
    }
  }
  return -1;
}

// ─── Voice exit (farewell / cancel while listening) ─────────────────────────

// Shared spoken-text normalizer for exit/farewell matching: lowercase,
// apostrophes dropped ("that's" -> "thats"), every other non-alphanumeric run
// becomes one space, then trimmed. Byte-safe for ASCII; multibyte (Hindi)
// utterances are passed through untouched and simply never match the ASCII
// phrase lists below — identical semantics to the original inline code in
// isExitPhrase(), extracted so isFarewellPhrase() matches with the SAME
// normalization instead of a subtly different copy.
static String normalizeSpokenText(const String &text) {
  String s;
  bool pendingSpace = false;
  for (size_t i = 0; i < text.length(); i++) {
    char c = text[i];
    if (c == '\'') continue;
    if (c >= 'A' && c <= 'Z') c = c - 'A' + 'a';
    bool alnum = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
    if (alnum) {
      if (pendingSpace && s.length() > 0) s += ' ';
      pendingSpace = false;
      s += c;
    } else {
      pendingSpace = true;
    }
  }
  return s;
}

// Optional leading courtesy word ("okay thank you", "hey nonu bye").
static String stripExitCourtesyPrefix(const String &s) {
  static const char *prefixes[] = { "okay ", "ok ", "alright ", "hey nonu ", nullptr };
  for (int p = 0; prefixes[p] != nullptr; p++) {
    if (s.startsWith(prefixes[p])) {
      return s.substring(strlen(prefixes[p]));
    }
  }
  return s;
}

bool VoiceCommandManager::isExitPhrase(const String &text) {
  // Normalize: lowercase, apostrophes dropped ("that's" -> "thats"), every
  // other non-alphanumeric run becomes one space, then trimmed.
  String s = normalizeSpokenText(text);
  if (s.length() == 0) return false;

  s = stripExitCourtesyPrefix(s);

  static const char *phrases[] = {
    "thank you", "thanks", "thank you very much", "thanks a lot",
    "thank you bye", "thanks bye", "bye", "bye bye", "goodbye", "good bye",
    "go", "leave it", "cancel", "stop listening", "thats all",
    "that is all", "thats all thanks", "never mind", "nevermind", nullptr
  };
  for (int i = 0; phrases[i] != nullptr; i++) {
    if (s == phrases[i]) return true;
  }
  return false;
}

// ─── User farewell intent (conversation-ending) ─────────────────────────────
// True ONLY when the utterance itself clearly ENDS the conversation: an
// optional courtesy prefix, then optional gratitude, then the entire
// remainder must be a goodbye ("thank you so much bye", "bye bye",
// "see you later", or bare "thank you"). A request that follows the thanks —
// e.g. "thank you, can you explain one more thing?" — leaves a non-empty
// non-goodbye remainder and NEVER matches, so the conversation continues.
// Whole-utterance semantics, parsed fresh from the user's own words — never
// from the assistant's response or from device state.
bool VoiceCommandManager::isFarewellPhrase(const String &text) {
  String s = normalizeSpokenText(text);
  if (s.length() == 0) return false;

  s = stripExitCourtesyPrefix(s);

  // Strip LEADING gratitude (longest phrases first so "thank you so much"
  // is not left with a dangling "so much"). Repeats like "thanks thank you
  // bye" also strip cleanly. The gratitude is optional; what matters is the
  // goodbye that REMAINS.
  static const char *const GRATITUDE[] = {
    "thank you very much ", "thank you so much ", "thank you ",
    "thanks so much ", "thanks a lot ", "thanks ", nullptr
  };
  bool stripped = true;
  while (stripped) {
    stripped = false;
    for (int i = 0; GRATITUDE[i] != nullptr; i++) {
      if (s.startsWith(GRATITUDE[i])) {
        s = s.substring(strlen(GRATITUDE[i]));
        stripped = true;
        break;
      }
    }
  }
  s.trim();

  // Bare gratitude ("thank you" / "thanks") is a polite session end: the
  // goodbye turn answers it naturally ("You're welcome — goodbye!").
  if (s.length() == 0) return true;

  static const char *const FAREWELLS[] = {
    "bye", "bye bye", "good bye", "goodbye",
    "see you", "see you later", "see ya", "see you soon", "good night",
    nullptr
  };
  for (int i = 0; FAREWELLS[i] != nullptr; i++) {
    if (s == FAREWELLS[i]) return true;
  }
  return false;
}

// ─── Explicit loop-request vocabulary (looping is opt-in) ─────────────────────
// Loop playback activates ONLY when the utterance contains an explicit loop
// request, in English or Hindi (Devanagari + Romanized). It is parsed fresh
// from every utterance on the normalized lowercase text — never derived from
// device state, button presses or a previous session.
//
// Arduino String is byte-indexed; UTF-8 is safe here because every
// Devanagari byte is >= 0x80 (never a space), so space/start/end boundaries
// and byte positions are reliable for both languages.
//
// Multi-word phrases match anywhere; bare words ("loop") must be whole
// tokens (surrounded by space, edge or punctuation) so words that merely
// contain them ("lollipop", "bloop") or media titles cannot decide looping.

// Multi-word phrases may appear anywhere in the utterance.
static const char *const LOOP_PHRASES[] = {
  "in a loop", "on a loop", "on loop", "in loop", "loop mode",
  "keep repeating", "keep repeat", "on repeat", "in repeat",
  "loop me", "loop mein", "loop pe", "loop par", "loop laga", "loop chalao",
  "repeat karo", "repeat kar do", "again and again", "dohra do",
  "dobara dobara", "baar baar", "bar bar",
  "बार बार", "लूप में", "लूप मे", "फिर से फिर", nullptr
};

// Standalone loop words — must be WHOLE tokens in the utterance (surrounded
// by space, start/end edge or punctuation).
static const char *const LOOP_WORDS[] = {
  "loop", "repeatedly", "repeating",
  "dohrao", "dohraana", "dohra",
  "लूप", "दोहराओ", "दोहराना", "दोहरा", "दोहराएँ", "रिपीट", "रीपीट", nullptr
};
// Boundary-checked occurrence: does `word` appear in `s` surrounded by
// space, utterance edge or punctuation? Works for UTF-8 Hindi because
// Devanagari bytes are all >= 0x80, never equal to any boundary byte.
static bool containsAtBoundary(const String &s, const char *word) {
  const int wlen = strlen(word);
  int idx = 0;
  while ((idx = s.indexOf(word, idx)) >= 0) {
    const bool startOk = (idx == 0) || (s.charAt(idx - 1) == ' ');
    const int end = idx + wlen;
    const char endCh = (end < (int)s.length()) ? s.charAt(end) : ' ';
    const bool endOk = (endCh == ' ') || (endCh == ',') || (endCh == '.') ||
                       (endCh == '!') || (endCh == '?');
    if (startOk && endOk) return true;
    idx++;
  }
  return false;
}

static bool mentionsLoopRequest(const String &s) {
  for (int i = 0; LOOP_PHRASES[i] != nullptr; i++) {
    if (s.indexOf(LOOP_PHRASES[i]) >= 0) return true;
  }
  for (int i = 0; LOOP_WORDS[i] != nullptr; i++) {
    if (containsAtBoundary(s, LOOP_WORDS[i])) return true;
  }
  return false;
}

// Boundary-checked removal of one word/phrase occurrence (all occurrences,
// restarting at the same byte offset so adjacent duplicates collapse too).
static void removeAtBoundary(String &s, const char *word) {
  const int wlen = strlen(word);
  int idx = 0;
  while ((idx = s.indexOf(word, idx)) >= 0) {
    const bool startOk = (idx == 0) || (s.charAt(idx - 1) == ' ');
    const int end = idx + wlen;
    const char endCh = (end < (int)s.length()) ? s.charAt(end) : ' ';
    const bool endOk = (endCh == ' ') || (endCh == ',') || (endCh == '.') ||
                       (endCh == '!') || (endCh == '?');
    if (startOk && endOk) {
      s.remove(idx, wlen);
      s.replace("  ", " ");
      s.trim();
    } else {
      idx++;
    }
  }
}

// Strip the loop-request vocabulary (plus its dangling attachment particles,
// English + Hindi) so the media matcher sees the bare media name:
// "lesson in a loop" -> "lesson", "पाठ को लूप में चलाओ" -> "पाठ".
static String stripLoopWords(String s) {
  for (int i = 0; LOOP_PHRASES[i] != nullptr; i++) {
    removeAtBoundary(s, LOOP_PHRASES[i]);
  }
  for (int i = 0; LOOP_WORDS[i] != nullptr; i++) {
    removeAtBoundary(s, LOOP_WORDS[i]);
  }
  static const char *const PARTICLES[] = {
    "keep", "this", "it",
    "me", "mein", "pe", "par", "laga", "lagao", "chalao", "chalana",
    "kar", "karo",
    "में", "मे", "पे", "पर", "को", "का", "कै", "के", "लगा", "लगाओ", "चलाओ", nullptr
  };
  for (int i = 0; PARTICLES[i] != nullptr; i++) {
    removeAtBoundary(s, PARTICLES[i]);
  }
  s.replace("  ", " ");
  s.trim();
  return s;
}

// ─── Natural scheduling vocabulary (English + Hindi) ──────────────────────────
// Same UTF-8 guarantee as the loop vocabulary: every Devanagari byte is
// >= 0x80 (never a space), so byte-offset spans and space boundaries are
// reliable for both languages.

// Spoken number words for clock hours (STT often returns words, not digits).
static const struct { const char *w; int v; } NUM_WORDS[] = {
  {"one",1},{"two",2},{"three",3},{"four",4},{"five",5},{"six",6},
  {"seven",7},{"eight",8},{"nine",9},{"ten",10},{"eleven",11},{"twelve",12},
  {"ek",1},{"do",2},{"teen",3},{"chaar",4},{"char",4},
  {"paanch",5},{"paach",5},{"cheh",6},{"chah",6},{"saat",7},{"aath",8},
  {"nau",9},{"das",10},{"gyarah",11},{"barah",12},{"baarah",12},
  {"एक",1},{"दो",2},{"तीन",3},{"चार",4},{"पांच",5},{"पाँच",5},{"छह",6},
  {"छः",6},{"सात",7},{"आठ",8},{"नौ",9},{"दस",10},{"ग्यारह",11},{"बारह",12},
};

static bool numWordValue(const String &w, int &val) {
  // Bare digits ("8", "10") — also allow up to "23" for 24h speech.
  if (w.length() >= 1 && w.length() <= 2) {
    bool allDigits = true;
    for (size_t i = 0; i < w.length(); i++) {
      char c = w.charAt(i);
      if (c < '0' || c > '9') { allDigits = false; break; }
    }
    if (allDigits) { val = w.toInt(); return val >= 0; }
  }
  for (size_t i = 0; i < sizeof(NUM_WORDS) / sizeof(NUM_WORDS[0]); i++) {
    if (w == NUM_WORDS[i].w) { val = NUM_WORDS[i].v; return true; }
  }
  return false;
}

// Explicit schedule verb — ALONE it is enough to arm a schedule request
// ("schedule the english lesson for 6:30 pm tomorrow"), even without a
// parseable clock time (the device then asks a short clarification question
// instead of guessing a time).
static bool mentionsScheduleVerb(const String &s) {
  static const char *const VERBS[] = {
    "schedule", "scheduler",
    "schedule karo", "शेड्यूल", "time pe laga", "pe laga do",
    nullptr,
  };
  for (int i = 0; VERBS[i] != nullptr; i++) {
    if (s.indexOf(VERBS[i]) >= 0) return true;
  }
  return false;
}

// Space tokenizer that keeps each token's byte offset in the ORIGINAL string
// (used to remove the exact time span so the media matcher sees only the
// media name). Punctuation that cannot carry a schedule meaning is dropped.
struct TokInfo { String w; int start; };
static void splitTokens(const String &s, std::vector<TokInfo> &out) {
  out.clear();
  String cur;
  int curStart = 0;
  for (int i = 0; i < (int)s.length(); i++) {
    char c = s.charAt(i);
    if (c == ' ') {
      if (cur.length() > 0) { TokInfo t; t.w = cur; t.start = curStart; out.push_back(t); cur = ""; }
      continue;
    }
    if (cur.length() == 0) curStart = i;
    // Skip punctuation that never carries schedule meaning (STT noise).
    if (c == ',' || c == '!' || c == '?' || c == '"' || c == '\'' || c == ';') continue;
    cur += c;
  }
  if (cur.length() > 0) { TokInfo t; t.w = cur; t.start = curStart; out.push_back(t); }
}

// Marker vocabulary for the 12h/24h decision.
static bool isAmMarker(const String &w) {
  return w == "am" || w == "morning" || w == "subah" || w == "savere" ||
         w == "सुबह" || w == "सवेरे";
}
static bool isPmMarker(const String &w) {
  return w == "pm" || w == "evening" || w == "afternoon" || w == "tonight" ||
         w == "night" || w == "shaam" || w == "raat" || w == "dopahar" ||
         w == "शाम" || w == "रात" || w == "दोपहर";
}
static bool isTimeConfirmMarker(const String &w) {
  return w == "am" || w == "pm" || w == "baje" || w == "bajay" ||
         w == "bajye" || w == "बजे" || w == "oclock";
}

// Time/date/delay unit vocabulary for the RELATIVE-delay detector below.
static bool isDelayUnitWord(const String &w, int *outUnitSeconds) {
  // Match generous prefixes so STT variants ("minutes", "minute", "mins",
  // "mint", Hindi "मिनटें") all hit; "m" alone is too loose to match.
  static const struct { const char *p; int secs; } UNITS[] = {
    {"minute", 60},   {"minut", 60},  {"mint", 60},  {"mins", 60},  {"min", 60},
    {"hour", 3600},   {"hrs", 3600},  {"hr", 3600},
    {"second", 1},    {"secs", 1},    {"sec", 1},
    {"मिनट", 60},   {"घंटे", 3600}, {"घंटा", 3600},
    {"सेकंड", 1},   {nullptr, 0},
  };
  String cw = w;
  cw.replace(".", "");
  for (int i = 0; UNITS[i].p != nullptr; i++) {
    if (cw.startsWith(UNITS[i].p)) {
      if (outUnitSeconds) *outUnitSeconds = UNITS[i].secs;
      return true;
    }
  }
  return false;
}

// Connector that makes a number+unit count as a DELAY, not a bare media
// count: "after 2 minutes", "in 5 minutes", Hindi "2 minute baad".
static bool isDelayConnector(const String &w) {
  return w == "after" || w == "in" || w == "baad" || w == "बाद";
}

/**
 * Detect a spoken RELATIVE delay anywhere in the utterance, e.g.:
 *   "after 2 minutes", "in 30 minutes", "in 2 hours", "2 minute baad",
 *   "एक घंटे बाद", "after 90 seconds".
 *
 * A delay is confident only when number + unit AND a connector word are all
 * present, so ordinal media names ("play song two") cannot be misread as a
 * schedule. outSeconds is the delay; outStart/outLen is the exact byte span
 * of the spoken delay phrase for removal from the target text.
 *
 * Returns false — MUST NOT schedule — on any ambiguity (no connector, unit
 * without number, delay of 0).
 */
static bool findRelativeDelay(const String &s, int *outSeconds,
                              int *outStart, int *outLen) {
  std::vector<TokInfo> toks;
  splitTokens(s, toks);
  if (toks.size() < 2) return false;

  for (size_t i = 0; i < toks.size(); i++) {
    int num = -1;
    if (!numWordValue(toks[i].w, num) || num <= 0) continue;

    // The unit token immediately follows the number.
    if (i + 1 >= toks.size()) continue;
    int unitSecs = 0;
    if (!isDelayUnitWord(toks[i + 1].w, &unitSecs)) continue;

    // A delay connector must be present — before the number ("after 2
    // minutes", "in 5 minutes") or right after the unit ("2 minute baad").
    const int idx = (int)i;
    bool connectorBefore = idx > 0 && isDelayConnector(toks[idx - 1].w);
    bool connectorAfter  = (i + 2 < toks.size()) &&
                           isDelayConnector(toks[i + 2].w);
    if (!connectorBefore && !connectorAfter) continue;

    long long secs = (long long)num * unitSecs;
    if (secs <= 0 || secs > (long long)14 * 24 * 3600) continue;  // sane bound: ≤ 2 weeks

    // Byte span: connector (if before) → number → unit → (baad, if after).
    int first = connectorBefore ? idx - 1 : idx;
    int last  = (int)i + 1;
    if (connectorAfter) last = (int)i + 2;
    *outSeconds = (int)secs;
    *outStart = toks[first].start;
    *outLen = toks[last].start + (int)toks[last].w.length() - toks[first].start;
    return true;
  }
  return false;
}

// Recurring marker vocabulary: "at 7 PM every day", "daily", Hindi
// "हर रोज़" / "रोज़". Only an explicit repeat phrase creates a DAILY row.
static bool mentionsRecurringEveryday(const String &s) {
  static const char *const PH[] = {
    "every day", "everyday", "evryday", "daily", "each day",
    "har din", "har roz", "roz",
    "हर दिन", "हर रोज", "हर रोज़", "प्रतिदिन", "रोज", "रोज़",
    nullptr,
  };
  for (int i = 0; PH[i] != nullptr; i++) {
    if (containsAtBoundary(s, PH[i])) return true;
  }
  return false;
}

/**
 * Detect a spoken clock time anywhere in the utterance, e.g.:
 *   "at 10 pm", "6:30 am", "8 baje", "subah 8 baje", "6:30",
 *   "at seven", "बारह बजे रात".
 *
 * A time is CONFIRMED only when an explicit marker is present — a meridiem
 * word (am/pm/morning/evening/...), a baje/o'clock particle, or a HH:MM
 * colon form. A bare number is NEVER a time, so ordinary play requests
 * ("play 10 green bottles") cannot be misread as scheduling.
 *
 * outHour/outMinute are 24-hour local; outDayOffset is 0/1/2
 * (today/tomorrow/day-after-tomorrow — -1 folded to 0, past-time rolling
 * to tomorrow is decided by the caller against the live clock);
 * outStart/outLen is the exact UTF-8-safe byte span of the spoken time
 * (leading "at"/"for"/"ke" included) for removal in the target text.
 */
static bool findSpokenTime(const String &s, int *outHour, int *outMinute,
                           int *outDayOffset, int *outStart, int *outLen) {
  std::vector<TokInfo> toks;
  splitTokens(s, toks);
  if (toks.empty()) return false;

  // Day offset from explicit day phrases (boundary-checked words).
  int dayOffset = 0;
  if (s.indexOf("day after tomorrow") >= 0 || containsAtBoundary(s, "parso") ||
      containsAtBoundary(s, "parsho") || containsAtBoundary(s, "परसों") ||
      containsAtBoundary(s, "परसो")) {
    dayOffset = 2;
  } else if (containsAtBoundary(s, "tomorrow") || containsAtBoundary(s, "tommorow") ||
             containsAtBoundary(s, "tomarrow") || containsAtBoundary(s, "kal") ||
             containsAtBoundary(s, "कल")) {
    dayOffset = 1;
  }

  // Positions of meridiem markers (nearest to the hour token wins when both
  // families appear, e.g. "morning at 8 or evening at 9").
  std::vector<int> amAt, pmAt;
  for (size_t k = 0; k < toks.size(); k++) {
    String cw = toks[k].w;
    cw.replace(".", "");
    if (isAmMarker(cw)) amAt.push_back((int)k);
    else if (isPmMarker(cw)) pmAt.push_back((int)k);
  }

  for (size_t i = 0; i < toks.size(); i++) {
    String cw = toks[i].w;
    cw.replace(".", "");          // "a.m." → "am", "6:30." → "6:30"

    int hh = -1, mm = 0;
    bool colonForm = false;
    int colon = cw.indexOf(':');
    if (colon >= 0) {
      // "6:30" — hour and minute in ONE token.
      if (colon > 0 && cw.length() > colon + 1 && cw.length() <= 5) {
        String hpart = cw.substring(0, colon);
        String mpart = cw.substring(colon + 1);
        bool hOK = true, mOK = true;
        for (size_t k = 0; k < hpart.length(); k++) if (!isdigit((unsigned char)hpart[k])) hOK = false;
        for (size_t k = 0; k < mpart.length(); k++) if (!isdigit((unsigned char)mpart[k])) mOK = false;
        if (hOK && mOK && hpart.length() && mpart.length()) {
          hh = hpart.toInt(); mm = mpart.toInt(); colonForm = true;
        }
      }
    } else if (!numWordValue(cw, hh)) {
      continue;
    }
    if (hh < 0) {
      continue;
    }

    // Consume confirm markers immediately after the hour token.
    size_t j = i + 1;
    bool confirmed = colonForm;
    while (j < toks.size()) {
      String nw = toks[j].w;
      nw.replace(".", "");
      if (isTimeConfirmMarker(nw)) {
        confirmed = true;
        j++;
      } else {
        break;
      }
    }
    if (!confirmed) continue;    // bare number — not a time

    // Meridiem disambiguation: the nearest am/pm-family marker to the hour
    // token decides 12h→24h conversion ("subah 8" → 08:00, "raat 9" →
    // 21:00). With NO meridiem anywhere the hour stays literal
    // (24h-clock read of what was spoken) — "at 8" schedules 08:00.
    const int idx = (int)i;
    int bestAm = 1 << 30, bestPm = 1 << 30;
    for (int k : amAt) { int d = k > idx ? k - idx : idx - k; if (d < bestAm) bestAm = d; }
    for (int k : pmAt) { int d = k > idx ? k - idx : idx - k; if (d < bestPm) bestPm = d; }
    if (bestAm <= bestPm && bestAm <= 6) {
      if (hh == 12) hh = 0;                       // 12 am → 00:00
    } else if (bestPm <= 6) {
      if (hh < 12) hh += 12;                      // 10 pm → 22:00, 12 pm → 12:00
    }

    if (hh < 0 || hh > 23 || mm < 0 || mm > 59) continue;

    // Byte span of the time: from the hour token through the last marker.
    int spanStart = toks[i].start;
    int lastTok = (int)j - 1;
    int spanEnd = toks[lastTok].start + (int)toks[lastTok].w.length();
    // Include a leading "at"/"for"/"ke" connector in the removal span.
    if (i > 0) {
      String pw = toks[i - 1].w;
      if (pw == "at" || pw == "for" || pw == "ke") {
        spanStart = toks[i - 1].start;
        spanEnd = toks[lastTok].start + (int)toks[lastTok].w.length();
      }
    }

    *outHour = hh;
    *outMinute = mm;
    *outDayOffset = dayOffset;
    *outStart = spanStart;
    *outLen = spanEnd - spanStart;
    return true;
  }
  return false;
}

// Schedule/date/time vocabulary removal so the media matcher sees only the
// bare media name ("schedule the english lesson for 6:30 pm tomorrow" ->
// "english lesson", Hindi "कल सुबह 8 बजे पाठ चलाओ" -> "पाठ").
static void stripScheduleWords(String &s) {
  static const char *const WORDS[] = {
    // schedule verbs
    "schedule", "scheduler",
    // connectors / particles
    "at", "on", "for", "in", "to", "ke", "pe", "par", "me", "mein",
    "the", "a", "an", "this", "that", "my", "it",
    "kar", "karo", "kro", "karna", "dena", "lagao", "chalao", "chalu",
    "wala", "wali",
    // meridiem / clock words
    "am", "pm", "oclock", "baje", "bajay", "bajye",
    // day words
    "today", "tonight", "morning", "afternoon", "evening", "night",
    "tomorrow", "tommorow", "tomarrow", "kal", "aaj", "parso", "parsho",
    // relative-delay + recurring words (removed so the matcher sees only
    // the bare media name)
    "after", "every", "minutes", "minute", "mins", "min", "hours", "hour",
    "seconds", "second", "secs", "sec", "baad",
    "every day", "everyday", "evryday", "daily", "each day",
    "har din", "har roz", "roz",
    // Hindi (Devanagari)
    "सुबह", "सवेरे", "शाम", "रात", "दोपहर", "कल", "आज", "परसों", "परसो",
    "शेड्यूल", "time pe laga", "pe laga do",
    "बजे", "को", "के", "चलाओ", "लगाओ", "बाद", "मिनट", "मिनटें",
    "घंटे", "घंटा", "सेकंड", "हर दिन", "हर रोज", "हर रोज़", "प्रतिदिन",
    "रोज", "रोज़", nullptr,
  };
  for (int i = 0; WORDS[i] != nullptr; i++) {
    removeAtBoundary(s, WORDS[i]);
  }
  s.replace("  ", " ");
  s.trim();
}

VoiceIntent VoiceCommandManager::parse(const String &text) {
  VoiceIntent result = { Intent::UNKNOWN, "", "", "", false,
                         false, false, 0, 0, 0,
                         false, 0, false };

  String lower = StringUtils::toLowerCopy(StringUtils::trim(text));
  LOG_D(LOG_TAG_VOICE, "Parsing: '%s'", lower.c_str());

  if (lower.length() == 0) {
    return result;
  }

  // Every keyword check below (including the pre-existing stop/pause/play
  // blocks) runs on the normalized phrase, not the raw STT text.
  lower = normalizeCommand(lower);
  if (lower.length() == 0) {
    LOG_D(LOG_TAG_VOICE, "Only filler words — treating as UNKNOWN");
    return result;
  }

  // ─── Command keywords ──────────────────────────────────────────────────────
  if (lower == "stop" || lower.startsWith("stop ")) {
    result.intent = Intent::STOP;
    return result;
  }

  if (lower == "pause" || lower.startsWith("pause ")) {
    result.intent = Intent::PAUSE;
    return result;
  }

  if (lower == "resume" || lower == "continue" || lower == "play") {
    result.intent = Intent::RESUME;
    return result;
  }

  if (lower == "repeat" || lower.startsWith("repeat ")) {
    result.intent = Intent::REPEAT;
    return result;
  }

  if (lower == "next" || lower == "skip") {
    result.intent = Intent::NEXT;
    return result;
  }

  if (lower == "previous" || lower == "prev" || lower == "back") {
    result.intent = Intent::PREVIOUS;
    return result;
  }

  // "turn up/down" is ambiguous (volume vs brightness) so it is resolved by
  // whether the utterance mentions brightness; a bare "turn up" means volume.
  // ─── Volume & brightness control ─────────────────────────────────────────
  // Matching uses substring checks on the normalized phrase so word order and
  // extra words ("turn the volume up for me") still match.
  bool mentionsBright = lower.indexOf("bright") >= 0;
  bool hasNumber = containsDigit(lower);

  // Loose "turn/make" phrasing: "turn it up", "make it louder", "turn the
  // brightness down". Direction must be unambiguous, else fall through.
  if (lower.startsWith("turn ") || lower.startsWith("make ")) {
    bool up   = lower.indexOf("up") >= 0 || lower.indexOf("louder") >= 0 ||
                lower.indexOf("higher") >= 0 || lower.indexOf("brighter") >= 0;
    bool down = lower.indexOf("down") >= 0 || lower.indexOf("quieter") >= 0 ||
                lower.indexOf("lower") >= 0 || lower.indexOf("softer") >= 0 ||
                lower.indexOf("dimmer") >= 0 || lower.indexOf("darker") >= 0;
    if (up != down) {
      result.intent = mentionsBright ? (up ? Intent::BRIGHTER : Intent::DIMMER)
                                     : (up ? Intent::LOUDER : Intent::QUIETER);
      return result;
    }
  }

  // Mute / unmute (before other volume words — "unmute" contains "mute").
  // Unmute restores a comfortable mid-low level rather than a whisper.
  if (lower.indexOf("unmute") >= 0) {
    result.intent = Intent::SET_VOLUME;
    result.target = "40";
    return result;
  }
  if (lower.indexOf("mute") >= 0) {
    result.intent = Intent::SET_VOLUME;
    result.target = "0";
    return result;
  }

  // Complaint phrasing maps to the opposite action: "it's too loud" →
  // quieter, "it's too dark" → brighter, etc.
  if (lower.indexOf("too loud") >= 0) {
    result.intent = Intent::QUIETER;
    return result;
  }
  if (lower.indexOf("too quiet") >= 0 || lower.indexOf("too soft") >= 0) {
    result.intent = Intent::LOUDER;
    return result;
  }
  if (lower.indexOf("too bright") >= 0) {
    result.intent = Intent::DIMMER;
    return result;
  }
  if (lower.indexOf("too dark") >= 0 || lower.indexOf("too dim") >= 0) {
    result.intent = Intent::BRIGHTER;
    return result;
  }

  // Brightness: relative, then explicit numeric, then max/full.
  if (mentionsBright) {
    if (lower.indexOf("brighter") >= 0 || lower.indexOf("brightness up") >= 0 ||
        lower.indexOf("increase brightness") >= 0 || lower.indexOf("more brightness") >= 0 ||
        lower.indexOf("raise brightness") >= 0) {
      result.intent = Intent::BRIGHTER;
      return result;
    }
    if (lower.indexOf("dimmer") >= 0 || lower.indexOf("darker") >= 0 ||
        lower == "dim" || lower.indexOf("dim the") >= 0 ||
        lower.indexOf("brightness down") >= 0 || lower.indexOf("decrease brightness") >= 0 ||
        lower.indexOf("reduce brightness") >= 0 || lower.indexOf("less brightness") >= 0 ||
        lower.indexOf("lower brightness") >= 0) {
      result.intent = Intent::DIMMER;
      return result;
    }
    if (hasNumber) {
      // "set brightness to 10", "brightness 80" — level travels in target;
      // main.ino applies it directly on the 0–100 scale.
      int level = extractLeadingNumber(lower);
      if (level >= 0) {
        result.intent = Intent::SET_BRIGHTNESS;
        result.target = String(level);
        return result;
      }
    }
    if (lower.indexOf("max brightness") >= 0 || lower.indexOf("brightness max") >= 0 ||
        lower.indexOf("full brightness") >= 0) {
      result.intent = Intent::SET_BRIGHTNESS;
      result.target = "100";
      return result;
    }
  }

  // Volume: relative, then explicit numeric, then max/full. The numeric form
  // must stay after the relative checks so "volume up" never parses as a
  // number; the level travels in result.target and main.ino maps percentages
  // onto the 0–21 hardware scale.
  if (lower.indexOf("louder") >= 0 || lower.indexOf("volume up") >= 0 ||
      lower.indexOf("increase volume") >= 0 || lower.indexOf("more volume") >= 0 ||
      lower.indexOf("raise volume") >= 0) {
    result.intent = Intent::LOUDER;
    return result;
  }
  if (lower.indexOf("quieter") >= 0 || lower.indexOf("softer") >= 0 ||
      lower.indexOf("volume down") >= 0 || lower.indexOf("decrease volume") >= 0 ||
      lower.indexOf("less volume") >= 0 || lower.indexOf("lower volume") >= 0 ||
      lower.indexOf("reduce volume") >= 0) {
    result.intent = Intent::QUIETER;
    return result;
  }
  if (lower.indexOf("volume") >= 0 && hasNumber) {
    // "set volume to 100", "volume 50", "volume to 30 percent".
    int level = extractLeadingNumber(lower);
    if (level >= 0) {
      result.intent = Intent::SET_VOLUME;
      result.target = String(level);
      return result;
    }
  }
  if (lower.indexOf("max volume") >= 0 || lower.indexOf("volume max") >= 0 ||
      lower.indexOf("full volume") >= 0) {
    result.intent = Intent::SET_VOLUME;
    result.target = "100";
    return result;
  }

  // ─── Play command: "play <something>" or "open <something>" ────────────────
  // "open" is treated as an alias for "play" so the user can say either
  // "Play ABC" or "Open English Alphabet" — both resolve to a media search.
  //
  // Looping is OPT-IN: the "play" keyword alone NEVER enables it. The loop
  // flag comes only from an explicit loop request phrase in the utterance
  // (mentionsLoopRequest). A loop-phrased request without the play keyword
  // ("keep repeating this lesson", "lesson ko loop me chalao") is reshaped
  // into a loop PLAY on the recognized target — but only when no
  // volume/brightness/number control phrase is present, so control-domain
  // utterances keep their existing paths.
  bool isPlay = lower.startsWith("play ") || lower.startsWith("open ");
  bool loopWanted = mentionsLoopRequest(lower);

  // ─── Scheduling detection (natural voice scheduling) ────────────────────────
  // A schedule request is recognized ONLY from the utterance itself — never
  // from device state, button presses, a stale flag or a previous session.
  // Two trigger forms:
  //   1. an explicit schedule verb ("schedule the english lesson for 6:30 pm
  //      tomorrow", Hindi "kal 8 baje wala lesson chinla do"), or
  //   2. a confident spoken clock time in a play/open request ("play the
  //      maths lesson at 7 am", "play this lesson tomorrow morning at 8"), or
  //   3. a spoken relative delay in a play/open request ("play the science
  //      lesson after 2 minutes", "in 5 minutes", Hindi "2 minute baad").
  // A confident time REQUIRES an explicit marker (am/pm/morning/evening/baje
  // or a HH:MM colon form, or number+unit+connector for delays) — a bare
  // number is never a time or delay, so an ordinary "play XYZ" command can
  // NEVER be misread as a schedule.
  int schedHour = 0, schedMinute = 0, schedDay = 0, spanStart = 0, spanLen = 0;
  bool timeInUtterance = findSpokenTime(lower, &schedHour, &schedMinute,
                                        &schedDay, &spanStart, &spanLen);
  int relDelaySeconds = 0, relDelayStart = 0, relDelayLen = 0;
  bool delayInUtterance = findRelativeDelay(lower, &relDelaySeconds,
                                            &relDelayStart, &relDelayLen);
  bool recurringWanted = mentionsRecurringEveryday(lower);
  bool scheduleWanted = mentionsScheduleVerb(lower) || timeInUtterance ||
                        delayInUtterance;
  // Control-domain utterances keep their existing paths: a time-like word in
  // a volume/brightness/numeric request is a control, not a schedule.
  if (scheduleWanted && !timeInUtterance && !delayInUtterance &&
      !lower.startsWith("schedule ") &&
      (mentionsBright || hasNumber ||
       lower.indexOf("volume") >= 0 || lower.indexOf("louder") >= 0 ||
       lower.indexOf("quieter") >= 0 || lower.indexOf("mute") >= 0)) {
    scheduleWanted = false;
  }

  int playPrefixLen = 5;
  if (!isPlay) {
    if (lower.startsWith("schedule ") || lower.startsWith("schedule ")) {
      isPlay = true;
      playPrefixLen = 9;   // skip "schedule " / "schedule "
    } else if (scheduleWanted && !timeInUtterance && !mentionsBright && !hasNumber &&
        lower.indexOf("volume") < 0 && lower.indexOf("louder") < 0 &&
        lower.indexOf("quieter") < 0 && lower.indexOf("mute") < 0) {
      // Schedule-verb target-only form ("schedule the maths lesson for 6")
      // was handled above; remaining verb-led phrasings without the play
      // keyword are treated as the whole utterance being the request text.
      isPlay = true;
      playPrefixLen = 0;
    } else if (loopWanted && !mentionsBright && !hasNumber &&
        lower.indexOf("volume") < 0 && lower.indexOf("louder") < 0 &&
        lower.indexOf("quieter") < 0 && lower.indexOf("mute") < 0) {
      isPlay = true;
      playPrefixLen = 0;
    }
  }
  if (isPlay) {
    result.intent = scheduleWanted ? Intent::SCHEDULE : Intent::PLAY;
    // Extract the target after the keyword (5 chars for "play " or "open ";
    // 9 for "schedule " / "schedeul "; 0 for reshaped target-only requests).
    String target = StringUtils::trim(lower.substring(playPrefixLen));
    if (scheduleWanted) {
      // Re-detect the time span WITHIN the target text (byte indexes in the
      // full utterance are shifted by playPrefixLen) so removal is exact.
      int th = 0, tm = 0, td = 0, ts = 0, tl = 0;
      bool hasTime = findSpokenTime(target, &th, &tm, &td, &ts, &tl);
      if (hasTime) {
        target.remove(ts, tl);
        target.replace("  ", " ");
      }
      // Relative delay ("after 2 minutes", "in 5 minutes") — same exact-span
      // removal so the media matcher sees only the bare media name.
      int rSecs = 0, rStart = 0, rLen = 0;
      bool hasDelay = !hasTime &&
                      findRelativeDelay(target, &rSecs, &rStart, &rLen);
      if (hasDelay) {
        target.remove(rStart, rLen);
        target.replace("  ", " ");
      }
      stripScheduleWords(target);
      // Loop rides along ONLY when explicitly requested in the same utterance
      // ("play xyz at 10 pm tomorrow in a loop" → mode "loop"); never by
      // default for scheduled playback.
      if (loopWanted) {
        target = stripLoopWords(target);
        result.loop = target.length() > 0;
        if (!result.loop) target = "";   // bare "in a loop" + schedule → clarification path
      }
      result.schedule = true;
      result.hasTime = hasTime;
      if (hasTime) {
        result.hour = th;
        result.minute = tm;
        result.dayOffset = td;
      }
      result.relative = hasDelay;
      result.delaySeconds = hasDelay ? rSecs : 0;
      result.recurring = recurringWanted && (hasTime || hasDelay);
      result.target = StringUtils::trim(target);
      LOG_D(LOG_TAG_VOICE, "Schedule target: '%s'%s time=%d:%02d day+%d",
        result.target.c_str(), result.hasTime ? " time=" : " (NO TIME)",
        result.hour, result.minute, result.dayOffset);
      // Media resolution runs below for the schedule branch too: a match is
      // required before anything is created, and with no time spoken the
      // device handler asks a short clarification question instead of
      // creating an incorrect schedule.
    } else {
      if (loopWanted) {
        // Strip the loop vocabulary so the matcher sees the bare media name
        // ("lesson in a loop" -> "lesson" — the same lookup the single-shot
        // path uses). With no media target left ("play in a loop", bare
        // "loop"), degrade to the existing REPEAT control: it loops the
        // currently playing track and is harmless when idle, because
        // playFile/playPlaylist always reset the mode to SINGLE.
        target = stripLoopWords(target);
        if (target.length() == 0) {
          result.intent = Intent::REPEAT;
          return result;
        }
        result.loop = true;
      }
      result.target = target;

      LOG_D(LOG_TAG_VOICE, "Play target: '%s'%s",
        result.target.c_str(), result.loop ? " (loop requested)" : "");
    }

    // Try exact/partial match first
    const MediaEntry *match = SDManager::findMedia(result.target);
    if (match) {
      result.matchedPath = match->path;
      result.matchedName = match->name;
      LOG_I(LOG_TAG_VOICE, "Matched: %s → %s", result.target.c_str(), match->path.c_str());
      return result;
    }

    // Try fuzzy match (token-based scoring with Levenshtein tie-break).
    match = SDManager::findMediaFuzzy(result.target, 60);
    if (match) {
      result.matchedPath = match->path;
      result.matchedName = match->name;
      LOG_I(LOG_TAG_VOICE, "Fuzzy matched: %s → %s (tokenScore=%d)",
        result.target.c_str(), match->path.c_str(),
        StringUtils::tokenMatchScore(result.target, match->name));
      return result;
    }

    // Stage 2: AI-assisted selection. Local matching found no confident
    // match, so ask the LLM (via the AI Bridge /select-media endpoint) to
    // pick the best file from the SD card list. This handles spelling
    // differences ("Cinderella" -> "cindrella"), partial names, and
    // natural-language phrasing ("the English song" -> "Dream English
    // Songs") that defeat string matching. Reuses the device's existing
    // OpenAI key — no separate AI service is introduced.
    String aiName;
    const MediaEntry *aiMatch = AiMediaMatcher::selectMedia(result.target, aiName);
    if (aiMatch) {
      result.matchedPath = aiMatch->path;
      result.matchedName = aiMatch->name;
      LOG_I(LOG_TAG_VOICE, "AI matched: %s → %s",
        result.target.c_str(), aiMatch->path.c_str());
      return result;
    }

    // No match found (neither local nor AI)
    LOG_W(LOG_TAG_VOICE, "No media match for: '%s'", result.target.c_str());
    return result;
  }

  // ─── Unknown command ───────────────────────────────────────────────────────
  LOG_D(LOG_TAG_VOICE, "Unknown command: '%s'", lower.c_str());
  return result;
}

String VoiceCommandManager::intentToString(Intent intent) {
  switch (intent) {
    case Intent::PLAY:      return "PLAY";
    case Intent::SCHEDULE:  return "SCHEDULE";
    case Intent::STOP:      return "STOP";
    case Intent::PAUSE:     return "PAUSE";
    case Intent::RESUME:    return "RESUME";
    case Intent::REPEAT:    return "REPEAT";
    case Intent::NEXT:      return "NEXT";
    case Intent::PREVIOUS:  return "PREVIOUS";
    case Intent::LOUDER:         return "LOUDER";
    case Intent::QUIETER:        return "QUIETER";
    case Intent::SET_VOLUME:     return "SET_VOLUME";
    case Intent::BRIGHTER:       return "BRIGHTER";
    case Intent::DIMMER:         return "DIMMER";
    case Intent::SET_BRIGHTNESS: return "SET_BRIGHTNESS";
    default:                     return "UNKNOWN";
  }
}
