/**
 * string_utils.cpp — String manipulation helpers.
 * See: docs/FIRMWARE_DESIGN.md §4.18
 */
#include "string_utils.h"

#include <utility>  // std::swap

namespace StringUtils {

void toLower(String &s) {
  for (size_t i = 0; i < s.length(); i++) {
    s[i] = tolower(s[i]);
  }
}

String toLowerCopy(const String &s) {
  String result = s;
  toLower(result);
  return result;
}

String trim(const String &s) {
  int start = 0;
  int end = s.length() - 1;

  while (start <= end && isspace((unsigned char)s[start])) start++;
  while (end >= start && isspace((unsigned char)s[end])) end--;

  if (start > end) return "";
  return s.substring(start, end + 1);
}

std::vector<String> split(const String &s, char delimiter) {
  std::vector<String> tokens;
  String current;

  for (size_t i = 0; i < s.length(); i++) {
    if (s[i] == delimiter) {
      tokens.push_back(current);
      current = "";
    } else {
      current += s[i];
    }
  }
  tokens.push_back(current);
  return tokens;
}

// ─── Media-matching tokenization ─────────────────────────────────────────────
// Stop words that carry no media-identifying meaning. These are removed from
// spoken queries so that "play a dream english, play a dream english" reduces
// to the meaningful tokens ["dream", "english"].
static const char *const STOP_WORDS[] = {
  "a", "an", "the", "and", "or", "of", "to", "in", "on", "for",
  "play", "open", "start", "song", "music", "track", "file", "please",
  "can", "you", "me", "my", "i", "want", "listen", "hear", "now",
  "is", "it", "this", "that", "with", "from", "by", "some", "let",
  "lets", "us", "give", "show", "find", "get", "put", "turn", "make",
  "do", "be", "at", "as", "up", "down", "out", "over", "again", "also"
};
static const size_t STOP_WORD_COUNT = sizeof(STOP_WORDS) / sizeof(STOP_WORDS[0]);

static bool isStopWord(const String &w) {
  for (size_t i = 0; i < STOP_WORD_COUNT; i++) {
    if (w == STOP_WORDS[i]) return true;
  }
  return false;
}

std::vector<String> tokenize(const String &s) {
  std::vector<String> tokens;
  String current;

  // Split on any non-alphanumeric character (spaces, commas, punctuation).
  for (size_t i = 0; i < s.length(); i++) {
    char c = tolower((unsigned char)s[i]);
    if (isalnum((unsigned char)c)) {
      current += c;
    } else {
      if (current.length() > 0) {
        // Drop stop words and single characters (e.g. stray "1" from "1 to 1001"
        // is kept because it is 2+ chars only if combined; bare digits are kept
        // since they are meaningful in titles like "1 to 1001").
        if (current.length() >= 2 && !isStopWord(current)) {
          tokens.push_back(current);
        }
        current = "";
      }
    }
  }
  if (current.length() >= 2 && !isStopWord(current)) {
    tokens.push_back(current);
  }

  // De-duplicate (preserving first-seen order). STT often repeats phrases,
  // e.g. "play a dream english, play a dream english" -> ["dream", "english"].
  std::vector<String> unique;
  for (const String &t : tokens) {
    bool seen = false;
    for (const String &u : unique) {
      if (u == t) { seen = true; break; }
    }
    if (!seen) unique.push_back(t);
  }
  return unique;
}

// Check whether `queryToken` is present in `targetTokens`. Matches exact, or
// as a prefix in either direction (handles plurals / verb forms:
// "count" -> "counting" and "counting" -> "count"), or as a substring of any
// target token (handles "english" inside "englishman").
static bool tokenInTarget(const String &queryToken,
                         const std::vector<String> &targetTokens) {
  for (const String &t : targetTokens) {
    if (t == queryToken) return true;
    // Target is prefix of query: "count" matches "counting", "counted", "counts".
    if (t.startsWith(queryToken) && queryToken.length() >= 3) return true;
    // Query is prefix of target: "counting" matches "count".
    if (queryToken.startsWith(t) && t.length() >= 3) return true;
    // Substring match: "english" matches "englishman"; "dream" matches "dreams".
    if (t.indexOf(queryToken) >= 0 && queryToken.length() >= 4) return true;
    // Reverse substring: target token inside query (rare, but cheap to check).
    if (queryToken.indexOf(t) >= 0 && t.length() >= 4) return true;
  }
  return false;
}

int tokenMatchScore(const String &query, const String &target) {
  std::vector<String> queryTokens = tokenize(query);
  std::vector<String> targetTokens = tokenize(target);

  if (queryTokens.empty()) return 0;
  if (targetTokens.empty()) return 0;

  int matched = 0;
  for (const String &qt : queryTokens) {
    if (tokenInTarget(qt, targetTokens)) matched++;
  }

  // Score = percentage of query tokens found in the target.
  return (matched * 100) / (int)queryTokens.size();
}

int fuzzyMatch(const String &a, const String &b) {
  String s1 = toLowerCopy(a);
  String s2 = toLowerCopy(b);

  int len1 = s1.length();
  int len2 = s2.length();

  if (len1 == 0 && len2 == 0) return 100;
  if (len1 == 0 || len2 == 0) return 0;

  // Levenshtein distance (O(n*m) with rolling array)
  int *prev = new int[len2 + 1];
  int *curr = new int[len2 + 1];

  for (int j = 0; j <= len2; j++) prev[j] = j;

  for (int i = 1; i <= len1; i++) {
    curr[0] = i;
    for (int j = 1; j <= len2; j++) {
      int cost = (s1[i - 1] == s2[j - 1]) ? 0 : 1;
      curr[j] = min(min(curr[j - 1] + 1, prev[j] + 1), prev[j - 1] + cost);
    }
    std::swap(prev, curr);
  }

  int distance = prev[len2];
  delete[] prev;
  delete[] curr;

  int maxLen = max(len1, len2);
  return max(0, 100 - (distance * 100 / maxLen));
}

bool containsToken(const String &text, const String &keyword) {
  String lowerText = toLowerCopy(text);
  String lowerKeyword = toLowerCopy(keyword);
  return lowerText.indexOf(lowerKeyword) >= 0;
}

String urlEncode(const String &s) {
  String encoded;
  encoded.reserve(s.length() * 3);

  // RFC 3986 path-segment percent-encoding: exactly the same "unreserved"
  // allowance as before — alphanumeric plus the safe punctuation set — but a
  // SPACE now encodes to %20 instead of '+'. Space-as-'+' is the
  // form/query convention (application/x-www-form-urlencoded); inside a URL
  // PATH segment a '+' is a literal plus sign. The AI bridge decodes the
  // path verbatim and used to receive (and SPEAK) 'You+have+a+reminder…',
  // with pyttsx3 reading each '+' as the word "plus" — the reported
  // "you endup … reminder …" garble was that sentence being told verbatim
  // to the TTS engine.
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.' || c == '~') {
      encoded += c;
    } else {
      char buf[4];
      snprintf(buf, sizeof(buf), "%%%02X", (unsigned char)c);
      encoded += buf;
    }
  }
  return encoded;
}

}  // namespace StringUtils
