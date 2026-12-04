/**
 * string_utils.h — String manipulation helpers.
 * See: docs/FIRMWARE_DESIGN.md §4.18
 */
#pragma once

#include <Arduino.h>
#include <vector>

namespace StringUtils {

/** Convert string to lowercase (in-place). */
void toLower(String &s);

/** Return a lowercase copy. */
String toLowerCopy(const String &s);

/** Trim leading and trailing whitespace. */
String trim(const String &s);

/** Split string by delimiter into vector. */
std::vector<String> split(const String &s, char delimiter);

/**
 * Tokenize a string for media matching: lowercase, split on any
 * non-alphanumeric character, drop stop words ("a", "the", "play", ...)
 * and single characters, then de-duplicate (preserving first-seen order).
 *
 * Example: "a Dream English, play a Dream English" -> ["dream", "english"]
 */
std::vector<String> tokenize(const String &s);

/**
 * Token-based match score (0–100) for voice queries against media names.
 * Returns the percentage of `query` tokens (after stop-word removal) that
 * appear in `target` (exact or substring match for plurals/verb forms).
 * 100 = every spoken word is found in the media name.
 *
 * This is far more robust than Levenshtein for natural speech, which often
 * contains repeated phrases, filler words, and extra verbiage that inflate
 * edit distance while the actual keywords match perfectly.
 */
int tokenMatchScore(const String &query, const String &target);

/**
 * Levenshtein-lite fuzzy match score (0 = identical, higher = more different).
 * Returns a normalized score 0–100 where 100 = exact match.
 */
int fuzzyMatch(const String &a, const String &b);

/**
 * Check if any token in `text` matches `keyword` (case-insensitive).
 */
bool containsToken(const String &text, const String &keyword);

/**
 * URL-encode a string (for HTTP query params).
 */
String urlEncode(const String &s);

}  // namespace StringUtils
