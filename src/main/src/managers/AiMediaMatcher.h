/**
 * AiMediaMatcher.h — AI-assisted media selection (Stage 2 of hybrid matcher).
 * See: docs/FIRMWARE_DESIGN.md §4.9 (VoiceCommandManager)
 *
 * When the fast local token matcher (SDManager::findMedia / findMediaFuzzy)
 * cannot confidently resolve a spoken request to a file on the SD card, the
 * VoiceCommandManager calls AiMediaMatcher::selectMedia(). This sends the
 * spoken query + the list of available media filenames + the device's
 * OpenAI API key to the AI Bridge's POST /select-media endpoint, which
 * forwards them to the OpenAI-compatible LLM and returns the single
 * best-matching filename (constrained to the provided list).
 *
 * This reuses the existing AI infrastructure (the device's stored OpenAI
 * key, fetched from the backend via /device/ai-config) rather than
 * introducing a separate AI service. The interaction is modular so it can
 * be reused for future voice commands.
 *
 * Contract with AI Bridge /select-media:
 *   Request  (application/json):
 *     {
 *       "query":  "Play Cinderella",
 *       "media":  ["cindrella.mp3", "Dream English Songs.mp3", ...],
 *       "apiKey": "sk-...",
 *       "baseUrl": "https://api.openai.com/v1",   // optional
 *       "model":  "gpt-4o-mini"                    // optional
 *     }
 *   Response (application/json):
 *     { "name": "cindrella.mp3" }   // exact filename from the list, or ""
 */
#pragma once

#include <Arduino.h>
#include "SDManager.h"  // for MediaEntry / getMediaIndex()

class AiMediaMatcher {
public:
    /**
     * Ask the AI Bridge /select-media endpoint to pick the best-matching
     * media for a spoken query from the current SD-card media index.
     *
     * On success, `outName` is set to the exact media name (as stored in the
     * SD index) and the corresponding MediaEntry pointer is returned. The
     * caller can then use entry->path to start playback.
     *
     * Returns nullptr if:
     *   - the AI Bridge is unreachable / returns an error
     *   - no API key is configured for the device
     *   - the LLM could not confidently match any file
     *   - the LLM's answer is not present in the SD index (defensive)
     *
     * `outName` is always cleared on entry. On a successful match it holds
     * the chosen name (useful for logging even when the entry is found).
     */
    static const MediaEntry *selectMedia(const String &query, String &outName);

    /**
     * Convenience overload that returns just the chosen media name (or an
     * empty string on failure). Use selectMedia() when you also need the
     * MediaEntry path.
     */
    static String selectMediaName(const String &query);

private:
    /** Build the JSON body for POST /select-media from the SD media index. */
    static String buildRequestBody(const String &query,
                                   const std::vector<MediaEntry> &media,
                                   const String &apiKey);
};
