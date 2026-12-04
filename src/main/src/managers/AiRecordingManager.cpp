/**
 * AiRecordingManager.cpp — Long-press AI recording to SD card.
 *
 * Phase 1: Device recording only. No AI processing or dashboard sync yet.
 *
 * Recording format: 16-bit mono PCM WAV at 16 kHz (matches existing STT format).
 * File naming: /ai_recordings/rec_<timestamp>_<id>.wav
 * Metadata: JSON sidecar file alongside each WAV.
 */
#include "AiRecordingManager.h"
#include "SDManager.h"
#include "DisplayManager.h"
#include "EventBus.h"
#include "WebApiClient.h"
#include "src/utils/logger.h"
#include "src/config/defaults.h"
#include "src/config/pins.h"
#include "src/utils/time_utils.h"

#include <SD_MMC.h>

// ─── Static members ──────────────────────────────────────────────────────────
AiRecordingState AiRecordingManager::s_state = AiRecordingState::IDLE;
uint8_t *AiRecordingManager::s_buffer = nullptr;
size_t AiRecordingManager::s_bufferCapacity = 0;
size_t AiRecordingManager::s_bufferUsed = 0;
unsigned long AiRecordingManager::s_recordingStartMs = 0;
AiRecordingMetadata AiRecordingManager::s_lastMetadata = {};
String AiRecordingManager::s_recordingId = "";

// ─── Initialization ──────────────────────────────────────────────────────────

bool AiRecordingManager::begin() {
  LOG_I(LOG_TAG_AI, "AiRecordingManager initializing...");

  // Allocate buffer for maximum recording duration.
  // 60 s @ 16 kHz, 16-bit mono = 1,920,000 bytes + 44-byte header ≈ 1.83 MB.
  // ESP32-S3 has 8 MB PSRAM, so this is well within budget.
  s_bufferCapacity = (size_t)AI_RECORD_MAX_MS * (MIC_SAMPLE_RATE / 1000) * sizeof(int16_t) + WAV_HEADER_SIZE;
  s_buffer = (uint8_t *)ps_malloc(s_bufferCapacity);

  if (!s_buffer) {
    LOG_E(LOG_TAG_AI, "PSRAM alloc failed (%u bytes) — trying internal RAM", (unsigned)s_bufferCapacity);
    s_buffer = (uint8_t *)malloc(s_bufferCapacity);
    if (!s_buffer) {
      LOG_E(LOG_TAG_AI, "malloc also failed — AI recording unavailable");
      return false;
    }
  }

  s_bufferUsed = 0;
  s_state = AiRecordingState::IDLE;

  LOG_I(LOG_TAG_AI, "AiRecordingManager ready (buffer=%u bytes in %s)",
        (unsigned)s_bufferCapacity,
        ESP.getPsramSize() > 0 ? "PSRAM" : "RAM");
  return true;
}

// ─── State queries ───────────────────────────────────────────────────────────

AiRecordingState AiRecordingManager::getState() {
  return s_state;
}

bool AiRecordingManager::isRecording() {
  return s_state == AiRecordingState::RECORDING;
}

// ─── Recording control ───────────────────────────────────────────────────────

bool AiRecordingManager::startRecording() {
  if (s_state != AiRecordingState::IDLE) {
    LOG_W(LOG_TAG_AI, "startRecording: not idle (state=%d)", (int)s_state);
    return false;
  }

  if (!SDManager::isMounted()) {
    LOG_E(LOG_TAG_AI, "startRecording: SD card not mounted");
    return false;
  }

  // Reset buffer state (reserve 44 bytes for WAV header)
  s_bufferUsed = WAV_HEADER_SIZE;
  s_recordingStartMs = millis();
  s_recordingId = generateRecordingId();

  // Write a placeholder WAV header (finalized with correct size on stop)
  memset(s_buffer, 0, WAV_HEADER_SIZE);

  s_state = AiRecordingState::RECORDING;

  // Show recording UI
  DisplayManager::showRecording("Recording...");

  LOG_I(LOG_TAG_AI, "Recording started (id=%s)", s_recordingId.c_str());
  return true;
}

bool AiRecordingManager::stopRecording() {
  if (s_state != AiRecordingState::RECORDING) {
    LOG_D(LOG_TAG_AI, "stopRecording: not recording (state=%d)", (int)s_state);
    return false;
  }

  s_state = AiRecordingState::SAVING;

  uint32_t durationMs = millis() - s_recordingStartMs;
  size_t pcmBytes = (s_bufferUsed > WAV_HEADER_SIZE) ? (s_bufferUsed - WAV_HEADER_SIZE) : 0;

  LOG_I(LOG_TAG_AI, "Recording stopped (duration=%lu ms, pcm=%u bytes)",
        durationMs, (unsigned)pcmBytes);

  // Discard very short recordings (< 500 ms) — likely accidental
  if (pcmBytes == 0 || durationMs < 500) {
    LOG_W(LOG_TAG_AI, "Recording too short (%lu ms) — discarding", durationMs);
    s_state = AiRecordingState::IDLE;
    DisplayManager::showToast("Too short — discarded");
    return false;
  }

  // Finalize the WAV header with actual data size
  writeWavHeader(s_buffer, pcmBytes);

  // Show saving UI
  DisplayManager::showConnecting("Saving...");

  // Save to SD card
  bool saved = saveToSd();

  if (saved) {
    s_state = AiRecordingState::COMPLETE;
    LOG_I(LOG_TAG_AI, "Recording saved: %s (%u bytes)",
          s_lastMetadata.filename.c_str(), (unsigned)s_bufferUsed);
    DisplayManager::showToast("Recording saved!");

    // Publish event for main.ino to handle (e.g. show idle, future sync)
    EventBus::publish(EventTopic::AiRecordingComplete, &s_lastMetadata);
  } else {
    s_state = AiRecordingState::ERROR;
    LOG_E(LOG_TAG_AI, "Recording save FAILED");
    DisplayManager::showToast("Save failed!");

    // Publish failure event
    String errMsg = "Failed to save recording";
    EventBus::publish(EventTopic::AiRecordingFailed, &errMsg);
  }

  // Brief delay so the user can see the result, then return to idle
  delay(800);
  s_state = AiRecordingState::IDLE;
  DisplayManager::returnToIdle();

  return saved;
}

void AiRecordingManager::cancelRecording() {
  if (s_state != AiRecordingState::RECORDING) return;

  LOG_W(LOG_TAG_AI, "Recording cancelled (duration=%lu ms)",
        millis() - s_recordingStartMs);

  s_state = AiRecordingState::IDLE;
  s_bufferUsed = 0;
  DisplayManager::returnToIdle();
}

// ─── Audio data input ────────────────────────────────────────────────────────

bool AiRecordingManager::writeAudio(const int16_t *data, size_t samples) {
  if (s_state != AiRecordingState::RECORDING) {
    return false;
  }

  size_t bytesToWrite = samples * sizeof(int16_t);

  if (s_bufferUsed + bytesToWrite > s_bufferCapacity) {
    LOG_W(LOG_TAG_AI, "Recording buffer full — auto-stopping");
    // Don't call stopRecording() here (it changes state and shows UI).
    // Return false so the caller knows to stop.
    return false;
  }

  memcpy(s_buffer + s_bufferUsed, data, bytesToWrite);
  s_bufferUsed += bytesToWrite;

  return true;
}

// ─── Safety limit ────────────────────────────────────────────────────────────

bool AiRecordingManager::checkSafetyLimit() {
  if (s_state != AiRecordingState::RECORDING) return false;

  unsigned long elapsed = millis() - s_recordingStartMs;
  if (elapsed >= (unsigned long)AI_RECORD_MAX_MS) {
    LOG_W(LOG_TAG_AI, "Safety limit reached (%lu ms) — auto-stopping", elapsed);
    return true;
  }
  return false;
}

// ─── Metadata ────────────────────────────────────────────────────────────────

const AiRecordingMetadata &AiRecordingManager::getLastMetadata() {
  return s_lastMetadata;
}

uint32_t AiRecordingManager::getRecordingDurationMs() {
  if (s_state != AiRecordingState::RECORDING) return 0;
  return millis() - s_recordingStartMs;
}

// ─── Private helpers ─────────────────────────────────────────────────────────

String AiRecordingManager::generateRecordingId() {
  // Combine millis() with a random suffix for uniqueness.
  // In the unlikely event of a reboot within the same millisecond,
  // the random component prevents collisions.
  unsigned long ts = millis();
  int randSuffix = random(1000, 9999);
  return String(ts) + "_" + String(randSuffix);
}

String AiRecordingManager::generateFilename() {
  // Format: rec_<epoch>_<random>
  // Uses NTP-synced time when available, falls back to millis().
  String prefix = "rec_";

  if (TimeUtils::isSynced()) {
    // Use epoch seconds for a stable, sortable filename
    time_t epoch = TimeUtils::nowEpoch();
    prefix += String((long)epoch);
  } else {
    // Fallback: use millis()
    prefix += String(millis());
  }

  // Add random suffix to prevent collisions
  prefix += "_" + String(random(1000, 9999));

  return prefix;
}

String AiRecordingManager::generateDatetime() {
  if (TimeUtils::isSynced()) {
    // Build ISO 8601 from NTP time
    return TimeUtils::nowDate() + "T" + TimeUtils::nowHHMMSS() + "Z";
  }
  // Fallback when NTP not synced
  return "unknown";
}

void AiRecordingManager::writeWavHeader(uint8_t *header, size_t pcmBytes) {
  // Standard WAV header for 16-bit mono PCM
  uint32_t byteRate = MIC_SAMPLE_RATE * 1 * 16 / 8;  // mono, 16-bit
  uint16_t blockAlign = 1 * 16 / 8;                   // mono, 16-bit
  uint32_t chunkSize = 36 + pcmBytes;

  memcpy(header, "RIFF", 4);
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

// ─── SD card save ────────────────────────────────────────────────────────────

bool AiRecordingManager::saveToSd() {
  // Ensure /ai_recordings/ directory exists
  if (!SDManager::exists("/ai_recordings")) {
    SDManager::mkdir("/ai_recordings");
    LOG_I(LOG_TAG_AI, "Created /ai_recordings/ directory");
  }

  // Build filenames
  String wavPath = "/ai_recordings/" + s_recordingId + ".wav";
  String jsonPath = "/ai_recordings/" + s_recordingId + ".json";

  // ── Write WAV file ───────────────────────────────────────────────────────
  File wavFile = SD_MMC.open(wavPath, "w");
  if (!wavFile) {
    LOG_E(LOG_TAG_AI, "Cannot create WAV file: %s", wavPath.c_str());
    return false;
  }

  size_t written = wavFile.write(s_buffer, s_bufferUsed);
  wavFile.close();

  if (written != s_bufferUsed) {
    LOG_E(LOG_TAG_AI, "WAV write incomplete: %u / %u bytes",
          (unsigned)written, (unsigned)s_bufferUsed);
    SD_MMC.remove(wavPath);
    return false;
  }

  LOG_I(LOG_TAG_AI, "WAV saved: %s (%u bytes)", wavPath.c_str(), (unsigned)written);

  // ── Write metadata JSON ──────────────────────────────────────────────────
  uint32_t durationMs = millis() - s_recordingStartMs;
  size_t pcmBytes = (s_bufferUsed > WAV_HEADER_SIZE) ? (s_bufferUsed - WAV_HEADER_SIZE) : 0;

  s_lastMetadata.id = s_recordingId;
  s_lastMetadata.filename = s_recordingId;
  s_lastMetadata.datetime = generateDatetime();
  s_lastMetadata.durationMs = durationMs;
  s_lastMetadata.fileSizeBytes = s_bufferUsed;
  s_lastMetadata.processingStatus = "pending";
  s_lastMetadata.syncStatus = "pending";
  s_lastMetadata.aiProcessingStatus = "pending";

  // IMPORTANT: write COMPACT JSON (no spaces after ':'). The sync scanner
  // matches on the raw literal "\"syncStatus\":\"pending\"" — pretty-printed
  // JSON ("syncStatus": "pending") never matches and recordings would never
  // be retried. Whitespace-tolerant helpers below also read this safely.
  File jsonFile = SD_MMC.open(jsonPath, "w");
  if (jsonFile) {
    jsonFile.print("{\n");
    jsonFile.print("\"id\":\"" + s_lastMetadata.id + "\",\n");
    jsonFile.print("\"filename\":\"" + s_lastMetadata.filename + "\",\n");
    jsonFile.print("\"datetime\":\"" + s_lastMetadata.datetime + "\",\n");
    jsonFile.print("\"durationMs\":" + String(durationMs) + ",\n");
    jsonFile.print("\"sizeBytes\":" + String(s_bufferUsed) + ",\n");
    jsonFile.print("\"pcmBytes\":" + String(pcmBytes) + ",\n");
    jsonFile.print("\"sampleRate\":" + String(MIC_SAMPLE_RATE) + ",\n");
    jsonFile.print("\"channels\":1,\n");
    jsonFile.print("\"bitsPerSample\":16,\n");
    jsonFile.print("\"processingStatus\":\"" + s_lastMetadata.processingStatus + "\",\n");
    jsonFile.print("\"syncStatus\":\"" + s_lastMetadata.syncStatus + "\",\n");
    jsonFile.print("\"aiProcessingStatus\":\"" + s_lastMetadata.aiProcessingStatus + "\",\n");
    // Recording kind: the device cannot distinguish reminders from free-form
    // audio (STT happens server-side), so every long-press recording is
    // uploaded as a normal AI recording. The backend's intent processor
    // decides — a transcript opening with "I am recording" / "please record"
    // is classified as a voice memo there and additionally appears in the
    // dashboard Media Library. Kept as an explicit field so a future
    // firmware-side classifier can flip it without another format change.
    jsonFile.print("\"kind\":\"ai-recording\"\n");
    jsonFile.print("}\n");
    jsonFile.close();
    LOG_I(LOG_TAG_AI, "Metadata saved: %s", jsonPath.c_str());
  } else {
    // Metadata save is non-fatal — the WAV is the important file
    LOG_W(LOG_TAG_AI, "Cannot create metadata file: %s (non-fatal)", jsonPath.c_str());
  }

  return true;
}

// ─── Sync / Upload ───────────────────────────────────────────────────────────

bool AiRecordingManager::uploadLastRecording() {
  if (s_lastMetadata.id.length() == 0) {
    LOG_W(LOG_TAG_AI, "uploadLastRecording: no recording metadata");
    return false;
  }

  if (s_lastMetadata.syncStatus == "synced") {
    LOG_D(LOG_TAG_AI, "uploadLastRecording: already synced");
    return true;
  }

  // Read WAV file from SD card
  String wavPath = "/ai_recordings/" + s_lastMetadata.id + ".wav";
  File wavFile = SD_MMC.open(wavPath, "r");
  if (!wavFile) {
    LOG_E(LOG_TAG_AI, "uploadLastRecording: cannot open %s", wavPath.c_str());
    return false;
  }

  size_t fileSize = wavFile.size();
  if (fileSize == 0) {
    wavFile.close();
    LOG_E(LOG_TAG_AI, "uploadLastRecording: empty file %s", wavPath.c_str());
    return false;
  }

  // Allocate buffer and read WAV data
  uint8_t *wavBuf = (uint8_t *)ps_malloc(fileSize);
  if (!wavBuf) {
    wavBuf = (uint8_t *)malloc(fileSize);
  }
  if (!wavBuf) {
    wavFile.close();
    LOG_E(LOG_TAG_AI, "uploadLastRecording: cannot alloc %u bytes", (unsigned)fileSize);
    return false;
  }

  size_t bytesRead = wavFile.read(wavBuf, fileSize);
  wavFile.close();

  if (bytesRead != fileSize) {
    free(wavBuf);
    LOG_E(LOG_TAG_AI, "uploadLastRecording: read %u of %u bytes",
          (unsigned)bytesRead, (unsigned)fileSize);
    return false;
  }

  // Upload to backend
  LOG_I(LOG_TAG_AI, "Uploading AI recording: %s (%u bytes)",
        s_lastMetadata.id.c_str(), (unsigned)fileSize);

  bool ok = WebApiClient::uploadAiRecording(
    s_lastMetadata.id,
    s_lastMetadata.datetime,
    s_lastMetadata.durationMs,
    wavBuf, fileSize);

  free(wavBuf);

  if (ok) {
    s_lastMetadata.syncStatus = "synced";
    _updateMetadataSyncStatus(s_lastMetadata.id, "synced");
    LOG_I(LOG_TAG_AI, "Upload succeeded: %s", s_lastMetadata.id.c_str());
  } else {
    s_lastMetadata.syncStatus = "failed";
    _updateMetadataSyncStatus(s_lastMetadata.id, "failed");
    LOG_W(LOG_TAG_AI, "Upload failed: %s (will retry next heartbeat)",
          s_lastMetadata.id.c_str());
  }

  return ok;
}

/**
 * Find a JSON string value for "key" regardless of whitespace between
 * the colon and the opening quote (compact "key":"x" vs pretty "key": "x").
 * Returns the index of the first character of the VALUE (i.e. just past the
 * opening quote), or -1 when the key is not present. An empty `expected`
 * matches ANY value (used to locate the value for rewrite).
 */
static int indexOfJsonStringValue(const String &content, const char *key, const String &expected) {
  String needle = String("\"") + key + "\"";
  int k = content.indexOf(needle);
  while (k >= 0) {
    int colon = content.indexOf(':', k + needle.length());
    if (colon < 0) return -1;
    int q = colon + 1;
    while (q < (int)content.length() &&
           (content.charAt(q) == ' ' || content.charAt(q) == '\t' ||
            content.charAt(q) == '\r' || content.charAt(q) == '\n')) {
      q++;
    }
    if (q < (int)content.length() && content.charAt(q) == '"') {
      int valueStart = q + 1;
      int end = content.indexOf('"', valueStart);
      if (end > valueStart) {
        if (expected.length() == 0 || content.substring(valueStart, end) == expected) {
          return valueStart;
        }
      }
      return -1; // key found, value differs (or empty)
    }
    k = content.indexOf(needle, q);
  }
  return -1;
}

int AiRecordingManager::getPendingUploadCount() {
  if (!SDManager::isMounted()) return 0;

  File dir = SD_MMC.open("/ai_recordings");
  if (!dir || !dir.isDirectory()) return 0;

  int count = 0;
  File entry = dir.openNextFile();
  while (entry) {
    String name = entry.name();
    if (name.endsWith(".json")) {
      String content = "";
      while (entry.available()) {
        content += (char)entry.read();
      }
      // Whitespace-tolerant match so metadata written either compact
      // ("syncStatus":"x") or pretty-printed ("syncStatus": "x") is found.
      if (indexOfJsonStringValue(content, "syncStatus", "pending") >= 0 ||
          indexOfJsonStringValue(content, "syncStatus", "failed") >= 0) {
        count++;
      }
    }
    entry.close();
    entry = dir.openNextFile();
  }
  dir.close();
  return count;
}

bool AiRecordingManager::uploadNextPending() {
  if (!SDManager::isMounted()) return false;
  if (!WebApiClient::isPaired()) return false;

  File dir = SD_MMC.open("/ai_recordings");
  if (!dir || !dir.isDirectory()) return false;

  File entry = dir.openNextFile();
  while (entry) {
    String name = entry.name();
    if (name.endsWith(".json")) {
      String recId = name.substring(0, name.length() - 5);

      String content = "";
      while (entry.available()) {
        content += (char)entry.read();
      }
      entry.close();

      bool needsUpload = (indexOfJsonStringValue(content, "syncStatus", "pending") >= 0 ||
                          indexOfJsonStringValue(content, "syncStatus", "failed") >= 0);
      if (!needsUpload) {
        entry = dir.openNextFile();
        continue;
      }

      // Extract datetime and durationMs from JSON (whitespace-tolerant, no
      // hardcoded offsets — the old +13/+14 skips silently dropped the first
      // character of datetime and the first digit of durationMs).
      String datetime = "unknown";
      uint32_t durationMs = 0;

      int dtIdx = indexOfJsonStringValue(content, "datetime", "");
      if (dtIdx >= 0) {
        int end = content.indexOf('"', dtIdx);
        if (end > dtIdx) datetime = content.substring(dtIdx, end);
      }

      int durIdx = content.indexOf("\"durationMs\"");
      if (durIdx >= 0) {
        int colon = content.indexOf(':', durIdx + 12);
        if (colon >= 0) {
          // String::toInt skips leading whitespace and stops at the first
          // non-digit, so this works for both compact and pretty JSON.
          durationMs = (uint32_t)content.substring(colon + 1).toInt();
        }
      }

      // Read WAV file
      String wavPath = "/ai_recordings/" + recId + ".wav";
      File wavFile = SD_MMC.open(wavPath, "r");
      if (!wavFile) {
        LOG_E(LOG_TAG_AI, "uploadNextPending: cannot open %s", wavPath.c_str());
        dir.close();
        return false;
      }

      size_t fileSize = wavFile.size();
      uint8_t *wavBuf = (uint8_t *)ps_malloc(fileSize);
      if (!wavBuf) wavBuf = (uint8_t *)malloc(fileSize);
      if (!wavBuf) {
        wavFile.close();
        LOG_E(LOG_TAG_AI, "uploadNextPending: cannot alloc %u bytes", (unsigned)fileSize);
        dir.close();
        return false;
      }

      size_t bytesRead = wavFile.read(wavBuf, fileSize);
      wavFile.close();

      if (bytesRead != fileSize) {
        free(wavBuf);
        dir.close();
        return false;
      }

      LOG_I(LOG_TAG_AI, "Uploading pending recording: %s (%u bytes)",
            recId.c_str(), (unsigned)fileSize);

      bool ok = WebApiClient::uploadAiRecording(
        recId, datetime, durationMs, wavBuf, fileSize);

      free(wavBuf);

      if (ok) {
        _updateMetadataSyncStatus(recId, "synced");
        LOG_I(LOG_TAG_AI, "Pending upload succeeded: %s", recId.c_str());
      } else {
        _updateMetadataSyncStatus(recId, "failed");
        LOG_W(LOG_TAG_AI, "Pending upload failed: %s", recId.c_str());
      }

      dir.close();
      return ok;
    }
    entry.close();
    entry = dir.openNextFile();
  }

  dir.close();
  return false;
}

void AiRecordingManager::_updateMetadataSyncStatus(const String &recId, const String &status) {
  String jsonPath = "/ai_recordings/" + recId + ".json";
  File jsonFile = SD_MMC.open(jsonPath, "r");
  if (!jsonFile) return;

  String content = "";
  while (jsonFile.available()) {
    content += (char)jsonFile.read();
  }
  jsonFile.close();

  // Locate the syncStatus VALUE (opening quote is just before valueStart) and
  // rewrite only the value. The old code used a fixed +16 offset that only
  // matched compact JSON and wrote the replacement INSIDE the old value,
  // corrupting the metadata (e.g. "syncStatus": "psyncednding").
  int valueStart = indexOfJsonStringValue(content, "syncStatus", "");
  if (valueStart >= 0) {
    int end = content.indexOf('"', valueStart);
    if (end > valueStart) {
      content = content.substring(0, valueStart) + status + content.substring(end);
    }
  }

  jsonFile = SD_MMC.open(jsonPath, "w");
  if (jsonFile) {
    jsonFile.print(content);
    jsonFile.close();
  }
}
