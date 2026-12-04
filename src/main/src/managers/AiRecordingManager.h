/**
 * AiRecordingManager.h — Long-press AI recording to SD card.
 *
 * Handles the "AI Recording Mode" triggered by a long press of the BOOT button.
 * Records audio while the button is held, saves WAV to /ai_recordings/ on
 * release, and stores metadata for later synchronization with the dashboard.
 *
 * Phase 1: Device recording only. No AI processing or dashboard sync yet.
 *
 * Recording format: 16-bit mono PCM WAV at 16 kHz (matches existing STT format).
 * File naming: /ai_recordings/rec_<timestamp>_<id>.wav
 * Metadata: JSON sidecar file alongside each WAV.
 */
#pragma once

#include <Arduino.h>

// ─── Recording states ────────────────────────────────────────────────────────
enum class AiRecordingState {
  IDLE,       // Not recording
  RECORDING,  // Recording in progress (button held)
  SAVING,     // Saving to SD card
  COMPLETE,   // Recording saved successfully
  ERROR,      // Error occurred
};

// ─── Recording metadata ──────────────────────────────────────────────────────
struct AiRecordingMetadata {
  String id;                // Unique recording ID
  String filename;          // Filename without extension (e.g. "rec_1234567890_abc")
  String datetime;          // ISO 8601 datetime string
  uint32_t durationMs;      // Recording duration in milliseconds
  size_t fileSizeBytes;     // Total file size (WAV header + PCM data)
  String processingStatus;  // "pending", "processing", "completed", "failed"
  String syncStatus;        // "pending", "syncing", "synced", "failed"
  String aiProcessingStatus; // "pending", "processing", "completed", "failed"
};

class AiRecordingManager {
public:
  /**
   * Initialize the AI recording manager.
   * Allocates the recording buffer in PSRAM.
   * Call once during setup() after SDManager::begin().
   */
  static bool begin();

  /** Returns current recording state. */
  static AiRecordingState getState();

  /** Returns true if currently recording. */
  static bool isRecording();

  // ─── Recording control ──────────────────────────────────────────────────

  /**
   * Start recording. Called when long-press is detected.
   * Returns false if already recording or SD card not mounted.
   */
  static bool startRecording();

  /**
   * Stop recording and save to SD card. Called when button is released.
   * Returns false if not recording.
   */
  static bool stopRecording();

  /**
   * Cancel recording without saving. Called on error or SD card removal.
   */
  static void cancelRecording();

  // ─── Audio data input ───────────────────────────────────────────────────

  /**
   * Write PCM audio data to the recording buffer.
   * Called from SpeechManager::captureAudio() when in AI recording mode.
   * @param data   Pointer to 16-bit PCM samples
   * @param samples Number of samples (not bytes)
   * @return true if data was written, false if buffer full or not recording
   */
  static bool writeAudio(const int16_t *data, size_t samples);

  // ─── Safety limit check ─────────────────────────────────────────────────

  /**
   * Check if the recording has exceeded the safety limit.
   * Should be called periodically during recording.
   * Returns true if the safety limit was reached (caller should stop recording).
   */
  static bool checkSafetyLimit();

  // ─── Metadata ───────────────────────────────────────────────────────────

  /** Get metadata for the last completed recording. */
  static const AiRecordingMetadata &getLastMetadata();

  /** Get recording duration in milliseconds (while recording). */
  static uint32_t getRecordingDurationMs();

  // ─── Sync / Upload ─────────────────────────────────────────────────────

  /**
   * Upload the last completed recording to the backend.
   * Reads the WAV file from SD card and sends it via WebApiClient.
   * Updates sync status on success/failure.
   * Returns true if upload succeeded.
   */
  static bool uploadLastRecording();

  /**
   * Get the number of recordings pending upload.
   * Called during heartbeat to know if there's work to do.
   */
  static int getPendingUploadCount();

  /**
   * Upload one pending recording from the /ai_recordings/ directory.
   * Scans for metadata JSON files with syncStatus == "pending".
   * Returns true if a recording was uploaded (or already synced).
   */
  static bool uploadNextPending();

private:
  static const int WAV_HEADER_SIZE = 44;

  static AiRecordingState s_state;
  static uint8_t *s_buffer;
  static size_t s_bufferCapacity;
  static size_t s_bufferUsed;
  static unsigned long s_recordingStartMs;
  static AiRecordingMetadata s_lastMetadata;
  static String s_recordingId;

  /** Generate a unique recording ID. */
  static String generateRecordingId();

  /** Generate filename from timestamp. */
  static String generateFilename();

  /** Generate ISO 8601 datetime string. */
  static String generateDatetime();

  /** Write WAV header to buffer. */
  static void writeWavHeader(uint8_t *header, size_t pcmBytes);

  /** Save WAV file and metadata JSON to SD card. */
  static bool saveToSd();

  /** Update the syncStatus field in a recording's metadata JSON on SD. */
  static void _updateMetadataSyncStatus(const String &recId, const String &status);
};
