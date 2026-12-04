/**
 * SDManager.cpp — SD_MMC card management and media index.
 * See: docs/FIRMWARE_DESIGN.md §4.5, docs/HARDWARE.md §2.4
 *
 * Reuse: mount + info from 01_sdmmc_card_test.ino
 */
#include "SDManager.h"
#include "src/config/pins.h"
#include "src/utils/logger.h"
#include "src/utils/string_utils.h"
#include "EventBus.h"
#include <errno.h>
#include <string.h>

// SDMMC clock: the ESP32-S3 Arduino cores differ here. Core 2.x defaulted to
// the conservative SDMMC_FREQ_DEFAULT (20 MHz); core 3.x defaults to
// SDMMC_FREQ_HIGHSPEED (40 MHz). This device mounts and reads fine but every
// WRITE fails — the classic marginal-signal profile at high clock speed on
// jumpered SD slot wiring. Running at SDMMC_FREQ_DEFAULT restored-write
// reliability on such hardware (probe results will confirm on the serial log).
#ifndef BOARD_MAX_SDMMC_FREQ
#define BOARD_MAX_SDMMC_FREQ SDMMC_FREQ_HIGHSPEED
#endif
#ifndef SDMMC_FREQ_DEFAULT
#define SDMMC_FREQ_DEFAULT 20000  // kHz; defined by the IDF SDMMC host driver
#endif
static const int kSdMmcFreqKHz = SDMMC_FREQ_DEFAULT;  // 20 MHz — see comment above

// ─── Path mapping (THE fix) ──────────────────────────────────────────────────
// The card is mounted AT "/sdcard" (SD_MMC.begin("/sdcard", ...)). The Arduino
// FS layer joins mountpoint + path on EVERY operation (vfs_api.cpp), so the
// card-relative form must be passed in: SDManager::open("/sdcard/X") would
// otherwise hit "/sdcard/sdcard/X" (errno=2 ENOENT). Core 2.x masked this by
// auto-creating every folder segment on open(create) — including a literal
// "/sdcard" folder at the card root — so old cards silently held
// /sdcard/sdcard/<categories>/... and everything "worked". Fresh PC-formatted
// cards are empty, so the double prefix fails outright. Every firmware-facing
// path stays "/sdcard/..." (media index, playback, downloads, dashboard); the
// SD-facing argument is normalized right at the SD_MMC boundary.
String SDManager::normalizePath(const String &path) {
  if (path == "/sdcard") return String("/");
  if (path.startsWith("/sdcard/")) return path.substring(7);
  return path;
}

bool SDManager::s_mounted = false;
std::vector<MediaEntry> SDManager::s_mediaIndex;

bool SDManager::begin() {
  LOG_I(LOG_TAG_SD, "Mounting SD_MMC (1-bit mode)...");

  // Set pins for 1-bit SD_MMC mode
  SD_MMC.setPins(SD_CLK, SD_CMD, SD_D0);

  if (!SD_MMC.begin("/sdcard", true, false, kSdMmcFreqKHz)) {  // 1-bit @ 20 MHz
    LOG_E(LOG_TAG_SD, "SD_MMC mount failed!");
    s_mounted = false;
    return false;
  }

  s_mounted = true;

  // Write probes: a card can mount and read perfectly while file CREATES fail
  // (card, wiring, or driver timing). Three probes discriminate the causes:
  //   PB8.TMP        — valid 8.3 short name, exercises NO LFN machinery
  //   probe long.tmp — long name with a space, requires a FATFS LFN entry
  //   PB8DIR/probe long file.tmp — new subfolder + spaced long name inside it
  // If ANY probe fails, remount at SDMMC_FREQ_PROBING (400 kHz) and re-probe:
  // success there proves write-timing (signal integrity) and leaves the card
  // mounted at a speed that works; failure everywhere means card/driver level.
  auto runProbes = []() -> bool {
    // Probes 1-3 use firmware-facing "/sdcard/..." paths, so they exercise the
    // same normalizePath mapping every real operation goes through.
    bool ok1 = false, ok2 = false, ok3 = false, ok4 = false;
    errno = 0;
    File p1 = SD_MMC.open(normalizePath("/sdcard/PB8.TMP"), "w");
    if (p1) {
      p1.write((const uint8_t *)"p1", 2);
      p1.close();
      SD_MMC.remove(normalizePath("/sdcard/PB8.TMP"));
      ok1 = true;
      LOG_I(LOG_TAG_SD, "SD write probe (8.3 name): OK");
    } else {
      LOG_E(LOG_TAG_SD, "SD WRITE PROBE (8.3 name) FAILED (errno=%d %s)",
            errno, strerror(errno));
    }

    errno = 0;
    File p2 = SD_MMC.open(normalizePath("/sdcard/probe long.tmp"), "w");
    if (p2) {
      p2.write((const uint8_t *)"p2", 2);
      p2.close();
      SD_MMC.remove(normalizePath("/sdcard/probe long.tmp"));
      ok2 = true;
      LOG_I(LOG_TAG_SD, "SD write probe (long name): OK");
    } else {
      LOG_E(LOG_TAG_SD, "SD WRITE PROBE (long name) FAILED (errno=%d %s)",
            errno, strerror(errno));
    }

    if (SD_MMC.exists(normalizePath("/sdcard/PB8DIR"))) SD_MMC.rmdir(normalizePath("/sdcard/PB8DIR"));
    errno = 0;
    if (!SD_MMC.mkdir(normalizePath("/sdcard/PB8DIR"))) {
      LOG_E(LOG_TAG_SD, "SD WRITE PROBE (subfolder mkdir) FAILED (errno=%d %s)",
            errno, strerror(errno));
    } else {
      errno = 0;
      File p3 = SD_MMC.open(normalizePath("/sdcard/PB8DIR/probe long file.tmp"), "w");
      if (p3) {
        p3.write((const uint8_t *)"p3", 2);
        p3.close();
        ok3 = true;
        LOG_I(LOG_TAG_SD, "SD write probe (long name in subfolder): OK");
      } else {
        LOG_E(LOG_TAG_SD, "SD WRITE PROBE (long name in subfolder) FAILED (errno=%d %s)",
              errno, strerror(errno));
      }
      SD_MMC.remove(normalizePath("/sdcard/PB8DIR/probe long file.tmp"));
      SD_MMC.rmdir(normalizePath("/sdcard/PB8DIR"));
    }
    // Probe 4 — path-mapping discriminator: write via a CARD-RELATIVE path.
    // The Arduino layer joins mountpoint + fpath, so this firmware's
    // card-absolute paths ("/sdcard/...") become /sdcard/sdcard/... on the
    // card. If this probe SUCCEEDS while probes 1-3 fail, the failure is the
    // path mapping, not the card.
    errno = 0;
    File p4 = SD_MMC.open("/P4REL.TMP", "w");
    if (p4) {
      p4.write((const uint8_t *)"p4", 2);
      p4.close();
      SD_MMC.remove("/P4REL.TMP");
      ok4 = true;
      LOG_I(LOG_TAG_SD, "SD write probe (card-relative path): OK");
    } else {
      LOG_E(LOG_TAG_SD, "SD WRITE PROBE (card-relative path) FAILED (errno=%d %s)",
            errno, strerror(errno));
    }
    return ok1 && ok2 && ok3 && ok4;
  };

  if (runProbes()) {
    LOG_I(LOG_TAG_SD, "SD writes verified at %d kHz", kSdMmcFreqKHz);
  } else {
    LOG_W(LOG_TAG_SD, "SD writes failed at %d kHz — remounting at 400 kHz to test signal timing",
          kSdMmcFreqKHz);
    SD_MMC.end();
    delay(50);
    SD_MMC.setPins(SD_CLK, SD_CMD, SD_D0);
    // 400 kHz = SDMMC_FREQ_PROBING (not always exposed by this core's
    // headers, and begin() takes a plain int frequency in kHz).
    if (!SD_MMC.begin("/sdcard", true, false, 400)) {
      LOG_E(LOG_TAG_SD, "SD remount at 400 kHz FAILED — card communication lost");
      s_mounted = false;
      return false;
    }
    s_mounted = true;
    if (runProbes()) {
      LOG_I(LOG_TAG_SD, "SD writes OK at 400 kHz — write-timing issue confirmed; running at 400 kHz (downloads will be slower)");
    } else {
      LOG_E(LOG_TAG_SD, "SD writes STILL fail at 400 kHz — NOT a timing issue; card or driver level");
    }
  }

  uint8_t cardType = SD_MMC.cardType();
  const char *typeStr = "Unknown";
  if (cardType == CARD_MMC) typeStr = "MMC";
  else if (cardType == CARD_SD) typeStr = "SD";
  else if (cardType == CARD_SDHC) typeStr = "SDHC";

  uint64_t total = SD_MMC.totalBytes();
  uint64_t used = SD_MMC.usedBytes();

  LOG_I(LOG_TAG_SD, "Mounted: type=%s, total=%llu KB, used=%llu KB (%d%%)",
    typeStr, total / 1024, used / 1024, (int)(used * 100 / (total + 1)));

  // Build media index
  rescan();

  EventBus::publish(EventTopic::SdMounted);
  return true;
}

bool SDManager::isMounted() {
  return s_mounted;
}

void SDManager::rescan() {
  if (!s_mounted) {
    LOG_W(LOG_TAG_SD, "rescan() called but SD not mounted");
    return;
  }

  LOG_I(LOG_TAG_SD, "Scanning media files...");
  s_mediaIndex.clear();

  // Scan only the root — scanDirectory() recurses into subdirectories
  // automatically. Scanning subfolders separately caused duplicate entries.
  scanDirectory("/sdcard", "");  // normalized to "/" inside scanDirectory

  LOG_I(LOG_TAG_SD, "Media index: %u files", (unsigned)s_mediaIndex.size());
}

// ─── File operations ─────────────────────────────────────────────────────────

bool SDManager::exists(const String &path) {
  if (!s_mounted) return false;
  return SD_MMC.exists(normalizePath(path));
}

File SDManager::open(const String &path, const char *mode) {
  if (!s_mounted) return File();
  return SD_MMC.open(normalizePath(path), mode);
}

bool SDManager::remove(const String &path) {
  if (!s_mounted) return false;
  return SD_MMC.remove(normalizePath(path));
}

bool SDManager::mkdir(const String &path) {
  if (!s_mounted) return false;
  return SD_MMC.mkdir(normalizePath(path));
}

bool SDManager::rename(const String &oldPath, const String &newPath) {
  if (!s_mounted) return false;
  return SD_MMC.rename(normalizePath(oldPath), normalizePath(newPath));
}

// ─── Media index ─────────────────────────────────────────────────────────────

size_t SDManager::getMediaCount() {
  return s_mediaIndex.size();
}

const std::vector<MediaEntry> &SDManager::getMediaIndex() {
  return s_mediaIndex;
}

const MediaEntry *SDManager::findMedia(const String &name) {
  String lowerName = StringUtils::toLowerCopy(name);

  // Exact match (case-insensitive)
  for (const auto &entry : s_mediaIndex) {
    if (StringUtils::toLowerCopy(entry.name) == lowerName) {
      return &entry;
    }
  }

  // Token-based match: every spoken keyword found in the media name.
  // This handles natural speech like "play a dream english, play a dream
  // english" → tokens ["dream","english"] → matches "Dream English Lets
  // Count 1 to 1001" with 100% token coverage.
  const MediaEntry *best = nullptr;
  int bestScore = 0;
  for (const auto &entry : s_mediaIndex) {
    int score = StringUtils::tokenMatchScore(name, entry.name);
    if (score == 100) {
      // All query tokens present — accept immediately.
      return &entry;
    }
    if (score > bestScore) {
      bestScore = score;
      best = &entry;
    }
  }
  // Accept a near-complete token match (>= 80%) here so common partial
  // queries resolve without falling through to the looser fuzzy step.
  if (best != nullptr && bestScore >= 80) {
    return best;
  }

  // Legacy partial substring match (kept for short single-word queries).
  for (const auto &entry : s_mediaIndex) {
    if (StringUtils::containsToken(StringUtils::toLowerCopy(entry.name), lowerName)) {
      return &entry;
    }
  }

  return nullptr;
}

const MediaEntry *SDManager::findMediaFuzzy(const String &name, int minScore) {
  const MediaEntry *best = nullptr;
  int bestScore = 0;

  // Primary scorer: token coverage. This is robust to repeated phrases,
  // filler words, and extra verbiage that defeat whole-string Levenshtein.
  for (const auto &entry : s_mediaIndex) {
    int score = StringUtils::tokenMatchScore(name, entry.name);
    if (score > bestScore) {
      bestScore = score;
      best = &entry;
    } else if (score == bestScore && best != nullptr) {
      // Tie-break with Levenshtein so the closer spelling wins.
      if (StringUtils::fuzzyMatch(name, entry.name) >
          StringUtils::fuzzyMatch(name, best->name)) {
        best = &entry;
      }
    }
  }

  // Zero-score rescue: token matching scores 0 when the spelling diverges
  // enough that no token overlaps ("cindrella" vs "Cinderella" share no
  // full token), yet the names are one typo apart. In that case the
  // Levenshtein tie-break never runs, so run it explicitly across ALL
  // entries and accept a close spelling. This keeps Stage 2 (AI matching)
  // reachable for the common misspelling case instead of failing here.
  if (bestScore == 0) {
    const MediaEntry *fuzzyBest = nullptr;
    int fuzzyBestScore = 0;
    for (const auto &entry : s_mediaIndex) {
      int f = StringUtils::fuzzyMatch(name, entry.name);
      if (f > fuzzyBestScore) {
        fuzzyBestScore = f;
        fuzzyBest = &entry;
      }
    }
    if (fuzzyBest != nullptr && fuzzyBestScore >= minScore) {
      LOG_I(LOG_TAG_SD, "Fuzzy match (Levenshtein rescue): '%s' → '%s' (%d%%)",
        name.c_str(), fuzzyBest->name.c_str(), fuzzyBestScore);
      return fuzzyBest;
    }
  }

  if (best != nullptr && bestScore >= minScore) {
    LOG_D(LOG_TAG_SD, "Fuzzy match: '%s' → '%s' (tokenScore=%d)",
      name.c_str(), best->name.c_str(), bestScore);
    return best;
  }

  return nullptr;
}

std::vector<const MediaEntry *> SDManager::getMediaByCategory(const String &category) {
  std::vector<const MediaEntry *> result;
  String lowerCat = StringUtils::toLowerCopy(category);

  for (const auto &entry : s_mediaIndex) {
    if (StringUtils::toLowerCopy(entry.category) == lowerCat) {
      result.push_back(&entry);
    }
  }
  return result;
}

// ─── Card info ───────────────────────────────────────────────────────────────

uint64_t SDManager::getTotalBytes() {
  if (!s_mounted) return 0;
  return SD_MMC.totalBytes();
}

uint64_t SDManager::getUsedBytes() {
  if (!s_mounted) return 0;
  return SD_MMC.usedBytes();
}

int SDManager::getUsedPercent() {
  uint64_t total = getTotalBytes();
  if (total == 0) return 0;
  return (int)(getUsedBytes() * 100 / total);
}

String SDManager::getCardType() {
  if (!s_mounted) return "None";
  uint8_t cardType = SD_MMC.cardType();
  if (cardType == CARD_MMC) return "MMC";
  if (cardType == CARD_SD) return "SD";
  if (cardType == CARD_SDHC) return "SDHC";
  return "Unknown";
}

// ─── Private ─────────────────────────────────────────────────────────────────

void SDManager::scanDirectory(const String &dirPath, const String &category) {
  // dirPath is firmware-facing ("/sdcard", "/sdcard/<cat>"); SD_MMC needs the
  // card-relative form ("/", "/<cat>"). Entry.path stays firmware-facing.
  File dir = SD_MMC.open(normalizePath(dirPath));
  if (!dir || !dir.isDirectory()) {
    LOG_D(LOG_TAG_SD, "scanDirectory: '%s' not found or not a dir", dirPath.c_str());
    return;
  }

  LOG_D(LOG_TAG_SD, "scanDirectory: scanning '%s' (category='%s')", dirPath.c_str(), category.c_str());

  File file = dir.openNextFile();
  while (file) {
    if (file.isDirectory()) {
      String subName = file.name();
      // Skip the TTS scratch folder: conversation answers written by
      // ConversationManager (/sdcard/tts/answer.wav) live here and must never
      // appear in the media index — a stale or 0-byte answer.wav would show
      // up as playable media ("answer") and pollute the dashboard index.
      if (subName.equalsIgnoreCase("tts")) {
        LOG_D(LOG_TAG_SD, "  [skip] %s/ (TTS scratch folder)", dirPath.c_str());
        file = dir.openNextFile();
        continue;
      }
      // Recurse into subdirectories (limit depth to 1)
      String subPath = dirPath + "/" + subName;
      String subCategory = category.length() > 0 ? category : String(file.name());
      LOG_D(LOG_TAG_SD, "  [dir] %s", subPath.c_str());
      scanDirectory(subPath, subCategory);
    } else {
      String filename = file.name();
      if (isAudioFile(filename)) {
        MediaEntry entry;
        entry.path = dirPath + "/" + filename;
        entry.name = stripExtension(filename);
        entry.category = category.length() > 0 ? category : "root";
        entry.sizeBytes = file.size();
        s_mediaIndex.push_back(entry);

        LOG_I(LOG_TAG_SD, "Indexed: %s (%s, %u bytes)",
          entry.path.c_str(), entry.category.c_str(), (unsigned)entry.sizeBytes);
      } else {
        LOG_D(LOG_TAG_SD, "  [skip] %s/%s (not audio)", dirPath.c_str(), filename.c_str());
      }
    }
    file = dir.openNextFile();
  }
}

bool SDManager::isAudioFile(const String &filename) {
  String lower = StringUtils::toLowerCopy(filename);
  return lower.endsWith(".mp3")
      || lower.endsWith(".wav")
      || lower.endsWith(".m4a")
      || lower.endsWith(".aac")
      || lower.endsWith(".ogg")
      || lower.endsWith(".flac")
      || lower.endsWith(".opus")
      || lower.endsWith(".wma");
}

String SDManager::stripExtension(const String &filename) {
  int dotIndex = filename.lastIndexOf('.');
  if (dotIndex > 0) {
    return filename.substring(0, dotIndex);
  }
  return filename;
}
