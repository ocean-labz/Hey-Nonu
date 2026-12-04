/**
 * WebApiClient.h — HTTPS REST client to backend with device token auth.
 * See: docs/FIRMWARE_DESIGN.md §4.10, docs/BACKEND_DESIGN.md §2
 *
 * Endpoints:
 *   POST /device/heartbeat
 *   POST /device/analytics
 *   GET  /media/manifest
 *   GET  /media/<id>/download
 *   GET  /ota/check?currentVersion=
 *   GET  /ota/<version>
 *   POST /devices/pair (pairing)
 */
#pragma once

#include <Arduino.h>
#include <HTTPClient.h>
#include "SDManager.h"   // for MediaEntry (media index in heartbeat)

// ─── Heartbeat payload ───────────────────────────────────────────────────────
struct HeartbeatPayload {
  int rssi;
  int heapFree;
  int heapMin;
  uint64_t uptimeSec;
  String firmware;
  String sdCardType;
  int sdUsedPercent;
  bool sdMounted;
  String nowPlaying;
  // SD-card media index (nullptr to omit from heartbeat).
  // Set to &SDManager::getMediaIndex() to include the full file listing.
  const std::vector<MediaEntry> *mediaIndex;
  // Two-way settings sync: when the DEVICE changed volume/brightness itself
  // (voice command), report the new values so the backend persists them
  // before echoing settings back — otherwise the stale DB value undoes the
  // change on the next beat. The backend ignores these when changed=false.
  bool volumeChanged;
  int volume;
  bool brightnessChanged;
  int brightness;
};

// ─── Analytics event (single play) ───────────────────────────────────────────
struct AnalyticsEventPayload {
  String mediaId;
  String mediaName;
  String topic;
  int durationSec;
  String source;     // voice|schedule|manual
  String startedAt;  // ISO 8601
  String endedAt;    // ISO 8601
};

// ─── Manifest item ───────────────────────────────────────────────────────────
struct ManifestItem {
  String id;
  String name;
  String category;
  String type;
  size_t sizeBytes;
  String checksum;
  String storageKey;
};

// ─── Pending download item (from heartbeat response) ─────────────────────────
// The backend returns a list of these in the heartbeat response when there is
// media assigned to the device but not yet present on its SD card. The firmware
// downloads each via GET /media/<id>/download and writes it to the SD card.
struct DownloadItem {
  String id;
  String name;
  String category;
  String type;
  String storageKey;
  String checksum;
  size_t sizeBytes;
};

// ─── Download progress callback ─────────────────────────────────────────────
// Optional callback invoked periodically while a media file is being streamed.
// bytesWritten is the cumulative count of bytes written to the SD card;
// totalBytes is the expected size (0 when unknown — the caller should render
// an indeterminate indicator). context is an opaque anchor the caller uses to
// map this file's progress into an overall percentage (see main.ino).
struct DownloadProgressContext {
  int basePercent;   // overall % when this file began (0..99)
  int spanPercent;   // overall % covered by this file (1..100 - basePercent)
};

typedef void (*DownloadProgressCallback)(size_t bytesWritten, size_t totalBytes,
                                         const DownloadProgressContext *context);

// ─── Pending delete item (from heartbeat response) ──────────────────────────
// The backend returns a list of these in the heartbeat response when the
// dashboard has queued files for deletion from the device's SD card. The
// firmware removes each file at /sdcard/<category>/<name>.<ext> and then
// rescans + re-sends its media index so the dashboard reflects the deletion.
struct DeleteItem {
  String name;
  String category;
};

// ─── Pending rename item (from heartbeat response) ──────────────────────────
// The backend returns a list of these in the heartbeat response when the
// dashboard has queued file renames on the device's SD card. The firmware
// renames each file at /sdcard/<category>/<name>.<ext> →
// /sdcard/<category>/<newName>.<ext> (keeping the original extension), then
// rescans + re-sends its media index so the dashboard reflects the new name.
struct RenameItem {
  String name;
  String category;
  String newName;
};

// ─── Schedule item (from heartbeat response) ─────────────────────────────────
// The backend returns a list of enabled schedules in the heartbeat response so
// the firmware can cache them locally and trigger playback at the scheduled
// time. The `days` field is pre-expanded to a 7-element array (0=Sun..6=Sat,
// 1=active) by the backend so the firmware does not need to parse JSON.
struct ScheduleItem {
  String id;
  String time;          // "HH:MM"
  int days[7];          // 0=Sun..6=Sat, 1=active, 0=inactive
  String type;          // daily|weekdays|weekends|custom|one-time|loop
  String mediaName;     // media to play
  String reminderSubject;  // AI reminder subject for the display ("" = none)
  String mode;          // single|loop|playlist|repeat|random
  bool enabled;
  //
  // Absolute fire date ("YYYY-MM-DD") for dated one-time schedules
  // (voice-created, dashboard-dated). Absent/older backends omit it → "".
  // Lets the local tick (a) never fire a one-time schedule before its
  // target date (an all-days match would otherwise fire it early),
  // (b) catch up on the SAME day after a reboot instead of skipping, and
  // (c) never re-fire a stale schedule on a later day.
  String targetDate;    // "YYYY-MM-DD" or "" (no date — legacy one-time)
};

// ─── Voice-created schedule result (POST /device/schedules) ───────────────────
// The device asks the backend to persist a one-time media playback schedule
// created from a natural voice command ("play the maths lesson at 10 pm
// tomorrow"). The backend re-verifies the media + past-time guard and returns
// the created platform Schedule row — its id lets the device upsert the new
// schedule into its local cache immediately (so it fires even if the next
// heartbeat is delayed), and the heartbeat keeps syncing the canonical row.
struct DeviceScheduleResult {
  String id;
  String title;
  String time;         // "HH:MM"
  String targetDate;   // "YYYY-MM-DD" ("" for a daily row)
  String type;         // "one-time" or "daily" (platform row type)
  String mode;         // single|loop|...
  bool verified;       // backend resolved mediaId + non-past time
  /**
   * Backend response body when verification FAILED (HTTP 4xx) — the media
   * name could not be resolved against this device's library. The caller
   * turns this into an honest spoken error instead of a false confirmation.
   */
  String mediaError;
};

class WebApiClient {
public:
  /** Initialize with backend URL + device token from ConfigManager. */
  static bool begin();

  /** Set the device token (after pairing). */
  static void setDeviceToken(const String &token);

  /** Returns true if a device token is configured. */
  static bool isPaired();

  /** HTTP status from the last request that reached the backend. */
  static int getLastStatusCode();

  // ─── Device-facing endpoints ──────────────────────────────────────────────

  /**
   * Send a heartbeat to the backend.
   * If outRescan is non-null, it will be set to true if the backend requested
   * an SD-card rescan (the caller should call SDManager::rescan() and send
   * another heartbeat with the updated index).
   * If outDownloads is non-null, it will be filled with the list of pending
   * downloads the backend wants the device to fetch (media assigned but not
   * yet on the SD card). The caller should download each file and then send
   * a follow-up heartbeat with the updated media index.
   * If outDeletes is non-null, it will be filled with the list of files the
   * backend wants the device to delete from its SD card (queued by the
   * dashboard). The caller should remove each file and then rescan + re-send
   * the media index.
   * If outRenames is non-null, it will be filled with the list of files the
   * backend wants the device to rename on its SD card (queued by the
   * dashboard). The caller should rename each file and then rescan + re-send
   * the media index.
   * If outSchedules is non-null, it will be filled with the list of enabled
   * schedules the backend wants the device to cache locally and trigger at
   * the scheduled time. The caller should sync them into SchedulerManager.
   * If outServerTime is non-null, it will be set to the backend's current Unix
   * epoch time (UTC seconds). The caller can use this to set the system clock
   * if NTP hasn't synced (e.g., no internet on the LAN).
   * If outSettingsJson is non-null, it will be filled with the device's
   * current settings as a JSON object string ({"volume":11,"brightness":80,
   * ...}) so the caller can apply them via SettingsManager::applyFromJson.
   * Empty when the backend did not include a settings object.
   */
  static bool sendHeartbeat(const HeartbeatPayload &payload, bool *outRescan = nullptr,
                            std::vector<DownloadItem> *outDownloads = nullptr,
                            std::vector<DeleteItem> *outDeletes = nullptr,
                            std::vector<RenameItem> *outRenames = nullptr,
                            std::vector<ScheduleItem> *outSchedules = nullptr,
                            time_t *outServerTime = nullptr,
                            String *outSettingsJson = nullptr);

  /** Drop the persistent backend TLS session (see HeartbeatTransport) so its
   *  ~35-40 KB of reserved mbedTLS memory returns to the heap for the
   *  duration of an AI turn (fresh STT/LLM/TTS handshakes need exactly one
   *  ~35 KB contiguous block; the field log recorded maxAlloc collapsing to
   *  14.8 KB while the session was held — every fresh handshake then failed
   *  with HTTPClient -1). The next heartbeat beat simply re-establishes the
   *  session. Returns true when a live session was actually dropped.
   *  Called from the mic/conversation tasks; closing between beats is safe —
   *  a beat that loses its socket mid-request falls into its own
   *  transport-failure backoff path. */
  static bool releaseBackendTls();

  /** Upload a batch of analytics events. */
  static bool sendAnalytics(const std::vector<AnalyticsEventPayload> &events);

  /**
   * Fetch the AI configuration (provider, endpoint, API key, STT/TTS
   * providers) that the parent saved via the dashboard AI Settings card.
   * The backend decrypts the stored API key and returns it over the
   * authenticated device channel (X-Device-Token). On success, the values
   * are persisted into ConfigManager NVS so SpeechManager uses the
   * dashboard-configured credentials for STT/TTS requests.
   *
   * This is called after pairing succeeds and periodically (every few
   * heartbeats) so the device picks up changes the parent makes in the
   * dashboard without a reboot.
   *
   * Returns true if the config was fetched and applied successfully.
   */
  static bool fetchAiConfig();

  /** Fetch the media manifest for this device. */
  static bool fetchManifest(std::vector<ManifestItem> &outItems);

  /**
   * Download a media file from the backend by its media id.
   * Streams the file content from GET /media/<id>/download to the localPath
   * on the SD card. After writing, verifies the file size matches
   * expectedSize; if not, deletes the partial/empty file and returns false
   * so the backend re-queues the download on the next heartbeat.
   * Returns true only when the full file is written and verified.
   *
   * If onProgress is non-null, it is invoked periodically during the stream
   * with the cumulative bytes written and the expected total (0 = unknown),
   * so the caller can paint live progress instead of jumping 0%→100%.
   * progressContext is passed through untouched to the callback.
   */
  static bool downloadMedia(const String &mediaId, const String &localPath,
                            size_t expectedSize = 0,
                            DownloadProgressCallback onProgress = nullptr,
                            const DownloadProgressContext *progressContext = nullptr);

  // ─── External integration tools (Hero's on-device LLM tool loop) ─────────

  /**
   * Fetch the owner user's registered external-integration tools (Devices
   * registered in the dashboard, e.g. a "Kids" room ESP32) in the same
   * OpenAI/Groq function-calling wire format McpServer::serializeToolsJson()
   * emits for Hero's LOCAL tools. outToolsJson is just the compact JSON
   * ARRAY string — the conversation loop splices it verbatim into its
   * "tools" array next to the local tools. This is what lets the LLM see
   * BOTH Hero's onboard hardware AND external devices in one turn.
   */
  static bool fetchIntegrationToolsJson(String &outToolsJson);

  /**
   * Execute one external-integration tool through the real gateway
   * (POST /device/integration-tools/invoke). Used by the conversation loop
   * ONLY for tool names that are NOT in the local McpServer registry —
   * local (onboard hardware) tools keep executing exactly as before via
   * McpServer::invokeTool(). On success outSpoken holds the REAL result the
   * external device reported ("The light is green."); outSuccess is the
   * gateway's honest success flag.
   */
  static bool invokeIntegrationTool(const String &toolName, const String &argsJson,
                                    String &outSpoken, bool &outSuccess);

  /**
   * Create a one-time media playback schedule (voice command). POSTs to
   * /device/schedules with device-token auth. The backend resolves the
   * media name to the user's library, refuses past times, and persists the
   * row into the SAME platform Scheduler the dashboard uses — so it shows
   * up with edit/cancel/delete there and executes via the existing
   * heartbeat-sync → SchedulerManager::tick() → playByName() machinery.
   *
   * mediaName must name a file that exists on THIS device (leave-to-SD
   * verification already done by the caller via SDManager::findMedia).
   * time is "HH:MM" 24-hour local, targetDate "YYYY-MM-DD" (device-local,
   * relative phrases resolved against the device's own NTP clock; EMPTY for
   * recurring schedules), recurrence "once" (default) or "daily" ("at 7 PM
   * every day" → the platform's DAILY row semantics), mode "single" or
   * "loop" — loop ONLY when the utterance explicitly asked for looping
   * (never by default).
   *
   * Returns true on HTTP 2xx with the created row in *out.
   */
  static bool createMediaSchedule(const String &mediaName, const String &time,
                                  const String &targetDate, const String &mode,
                                  const char *recurrence,
                                  DeviceScheduleResult *out);

  // ─── AI Recordings ─────────────────────────────────────────────────────────
  /**
   * Upload an AI recording to the backend.
   * Sends the WAV file as multipart/form-data with metadata fields
   * (recordingId, datetime, durationMs).
   * Returns true on success (HTTP 201); the backend is idempotent —
   * re-uploading the same recordingId is safe.
   */
  static bool uploadAiRecording(const String &recordingId,
                                 const String &datetime,
                                 uint32_t durationMs,
                                 const uint8_t *wavData, size_t wavSize);

  // ─── OTA ──────────────────────────────────────────────────────────────────

  /** Check for firmware updates. Returns true if update available. */
  static bool checkOtaUpdate(const String &currentVersion, String &outUrl,
                             String &outVersion);

  // ─── Pairing ──────────────────────────────────────────────────────────────

  /**
   * Ask the backend whether this device is ALREADY paired — BEFORE the
   * caller generates/displays/announces any OTP. The backend is the
   * authority on pairing state: the dashboard pairs via the backend, and
   * the device's own NVS flag can be lost (reflash, factory reset, corrupt
   * NVS) even though the dashboard still shows the device as paired.
   *
   * Uses a short-lived WiFiClient with a short timeout so it never
   * disturbs HTTPClient state and never delays boot when the backend is
   * unreachable. Any transport failure returns false with *outPaired
   * untouched — the caller then falls back to the normal pairing flow.
   *
   * The envelope returns "paired" as a JSON boolean, so this parses the raw
   * value directly — do NOT route it through extractJsonField(), which is a
   * string-only extractor (a boolean would misparse and every paired device
   * would boot into pairing mode).
   *
   * Returns true only when the backend answered (HTTP 200); check *outPaired.
   */
  static bool probePairingState(const String &deviceId, bool &outPaired);

  /**
   * Announce this device to the backend and publish the locally-generated OTP
   * so the parent dashboard can pair by entering that OTP. No auth required.
   * Called on boot when the device is unpaired (and re-registered periodically
   * while waiting). Returns true on success.
   */
  static bool registerDevice(const String &deviceId, const String &deviceName,
                             const String &otp, const String &firmware,
                             String *outToken = nullptr);

  /**
   * Poll the backend to claim the long-lived device token after the parent has
   * paired via the dashboard. Uses the OTP the device generated. On success,
   * stores the token in outToken. Returns true on success.
   */
  static bool claimToken(const String &deviceId, const String &otp,
                         String &outToken);

  /**
   * Verify OTP with backend to complete pairing.
   * On success, stores the device token.
   * Returns true on success.
   */
  static bool verifyOtp(const String &deviceId, const String &otp,
                        String &outToken);

private:
  static String s_backendUrl;
  static String s_deviceToken;
  static int s_lastStatusCode;

  /**
   * Self-healing URL fallback: returns the OTHER known backend URL
   * (production https://heynonu.com <-> local mDNS dev backend), or "" when
   * there is nothing left to try. Caller switches s_backendUrl, retries,
   * persists only when the retry gets any HTTP response (proven reachable)
   * and reverts in-memory otherwise.
   * @param tag short label for log lines ("heartbeat", "register", ...)
   */
  static String backendFallback(const char *tag);

  /** Build an authenticated request (adds X-Device-Token header). */
  static void addAuthHeaders(HTTPClient &http);

  /** Extract "text" field from a JSON response (simple parser). */
  static String extractJsonField(const String &json, const String &field);
};
