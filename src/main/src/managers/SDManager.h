/**
 * SDManager.h — SD_MMC card management and media index.
 * See: docs/FIRMWARE_DESIGN.md §4.5, docs/HARDWARE.md §2.4
 *
 * Reuse: mount + info from 01_sdmmc_card_test.ino
 */
#pragma once

#include <Arduino.h>
#include <SD_MMC.h>
#include <FS.h>
#include <vector>

// ─── Media index entry ────────────────────────────────────────────────────────
struct MediaEntry {
  String path;       // full path on SD, e.g. "/sdcard/stories/abc.mp3"
  String name;       // display name (without extension)
  String category;   // folder name, e.g. "stories"
  size_t sizeBytes;  // file size
};

class SDManager {
public:
  /** Mount SD card in 1-bit mode and build media index. */
  static bool begin();

  /** Returns true if SD card is mounted. */
  static bool isMounted();

  /** Re-scan SD and rebuild media index. */
  static void rescan();

  // ─── File operations ──────────────────────────────────────────────────────
  static bool exists(const String &path);
  static File open(const String &path, const char *mode);
  static bool remove(const String &path);
  static bool mkdir(const String &path);
  static bool rename(const String &oldPath, const String &newPath);

  /**
   * Map a firmware-facing SD path ("/sdcard/...") to the card-relative form
   * the FS layer expects. The card is mounted AT "/sdcard", so the FS layer
   * joins mountpoint + path on every call — a leading "/sdcard" must be
   * stripped first or FS looks for "/sdcard/sdcard/..." (errno=2 ENOENT).
   * "/sdcard" itself maps to "/"; other paths pass through unchanged.
   */
  static String normalizePath(const String &path);

  // ─── Media index ───────────────────────────────────────────────────────────
  /** Returns number of media files in the index. */
  static size_t getMediaCount();

  /** Returns a reference to the media index vector. */
  static const std::vector<MediaEntry> &getMediaIndex();

  /**
   * Find media by name (case-insensitive, partial match).
   * Returns pointer to entry or nullptr if not found.
   */
  static const MediaEntry *findMedia(const String &name);

  /**
   * Find media by fuzzy match (Levenshtein-lite).
   * Returns pointer to best match or nullptr if below threshold.
   */
  static const MediaEntry *findMediaFuzzy(const String &name, int minScore = 60);

  /**
   * Get all media in a category.
   */
  static std::vector<const MediaEntry *> getMediaByCategory(const String &category);

  // ─── Card info ─────────────────────────────────────────────────────────────
  static uint64_t getTotalBytes();
  static uint64_t getUsedBytes();
  static int getUsedPercent();
  static String getCardType();

private:
  static bool s_mounted;
  static std::vector<MediaEntry> s_mediaIndex;

  static void scanDirectory(const String &dirPath, const String &category);
  static bool isAudioFile(const String &filename);
  static String stripExtension(const String &filename);
};
