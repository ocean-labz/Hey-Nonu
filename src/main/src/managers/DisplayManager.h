/**
 * DisplayManager.h — ST7735 TFT display management.
 * See: docs/FIRMWARE_DESIGN.md §4.4, docs/HARDWARE.md §2.5
 */
#pragma once

#include <Arduino.h>
#include <Adafruit_ST7735.h>
#include <Adafruit_GFX.h>
#include <vector>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

// ─── Display screens (state machine) ─────────────────────────────────────────
enum class Screen {
  BOOT,
  SETUP,
  PAIRING,
  PAIRED,
  CONNECTING,
  IDLE,
  LISTENING,
  NOW_PLAYING,
  DOWNLOAD,
  UPDATE,
  SCHEDULED,
  DASHBOARD_OFFLINE,
  AI_RECORDING,
  ERROR_STATE,
  CONVERSATION,   // Normal AI conversation: thinking / responding phases
};

class DisplayManager {
public:
  static void begin();
  static void tick();
  static void setScreen(Screen screen);
  static Screen getScreen();
  static void setBrightness(int percent);
  /** Get the current backlight level (0–100 %). */
  static int getBrightness();
  static void showToast(const String &message, unsigned long durationMs = 3000);

  // Startup and connection feedback.
  static void showBoot(const String &version);
  static void showBootStage(const String &stage, const String &detail = "");
  static void showSetup(const String &apSsid, const String &apIP);
  static void showPairing(const String &deviceName, const String &deviceId, const String &otp);
  static void showPaired();
  static void showConnected();
  static void showConnecting(const String &message = "Connecting...");

  // Main interaction screens.
  static void showIdle(const String &time, int rssi, bool sdOk, bool wifiOk);
  static void showIdle(const String &time, int rssi, bool sdOk, bool wifiOk,
                       bool dashboardOk, const String &deviceName);
  static void updateIdleStatus(const String &time, int rssi, bool sdOk,
                               bool wifiOk, bool dashboardOk);
  /** Return to idle using the last known clock/connectivity snapshot. */
  static void returnToIdle();
  static void setDashboardStatus(bool online);
  static void showButtonFeedback();
  static void showListening();
  static void showRecording(const String &message = "Recording...");
  static void updateRecordingDuration(uint32_t durationMs);
  static void showNowPlaying(const String &title, const String &topic, const String &mode);
  static void showMediaNotFound(const String &name);
  /**
   * Persistent AI-reminder screen: heading + the reminder's subject as a
   * horizontally scrolling marquee so long subjects stay readable. Stays up
   * until the caller explicitly returns the display to idle (BOOT acknowledge
   * of the reminder alert) — no timeout of its own.
   */
  static void showReminder(const String &subject);
  // Normal AI conversation (Slice 1): thinking phase + text response phase.
  // Purely additive; no existing screen or draw path is modified.
  static void showConversationThinking();
  static void showConversationResponse(const String &response);
  static void showDownloadProgress(const String &name, int progress);
  /**
   * Lightweight in-place download progress update (no full screen redraw).
   * Pass progress = -1 to switch to the indeterminate sweeping-bar animation
   * (used when the total file size is unknown). Runs from the download loop. */
  static void updateDownloadProgress(int progress);
  static void showUpdateProgress(int progress, const String &version = "");
  static void showError(const String &message);
  static void showError(const String &title, const String &message);
  static void showNoWifi();
  static void showDashboardOffline();
  static void showSdMissing();

private:
  static Adafruit_ST7735 *s_tft;
  static Screen s_currentScreen;
  static int s_brightness;
  static String s_toastMessage;
  static unsigned long s_toastUntil;

  static String s_bootStage;
  static String s_bootDetail;
  static String s_idleTime;
  static String s_deviceName;
  static String s_playTitle;
  static String s_playTopic;
  static String s_playMode;
  static String s_operationName;
  static String s_errorMessage;
  // Reminder screen state (showReminder): subject text + marquee offset.
  static String s_reminderSubject;
  static int s_reminderScrollX;
  static int s_progress;
  static bool s_dashboardOnline;
  static bool s_wifiOnline;
  static bool s_sdOnline;
  static int s_rssi;
  // Conversation phase marker: true while the CONVERSATION screen shows the
  // thinking phase (drives mascot color / orbit animation). Set by the two
  // showConversation* functions; both phases share the same Screen enum value.
  static bool s_conversationThinking;
  static unsigned long s_lastAnimationMs;
  static unsigned long s_lastProgressMs;
  // AI recording screen: start time and the second currently shown (MM:SS).
  static unsigned long s_recordingStartMs;
  static uint32_t s_recordingShownSecs;
  static uint8_t s_animationFrame;

  static void drawStatusBar(int rssi, bool sdOk, bool wifiOk, bool dashboardOk);
  static void drawCenteredText(const String &text, int y, int size, uint16_t color);
  static void drawWrappedText(const String &text, int x, int y, int maxChars,
                              int size, uint16_t color, int lineHeight);
  static String ellipsize(const String &text, size_t maxChars);
  static String formatPlaybackTime(uint32_t milliseconds);
  static void drawMascot(int cx, int cy, uint16_t faceColor, bool happy, bool listening);
  static void drawPlaybackAnimation();
  static void drawPlaybackProgress();
  static void drawOfflineAnimation();
  static void drawDownloadAnimation();
  static void drawProgressBar(int x, int y, int width, int height, int progress,
                              uint16_t fillColor);
  static void drawToast();
  static void clearToast();
  static void redrawIdle();

  // ─── Text layout: word wrap + reusable scrollable text views ────────────
  // TextView pre-wraps a message ONCE when it is shown (word boundaries,
  // hard-split for over-long words) and tick() advances top over time only
  // when the wrapped text exceeds visibleLines. State resets per message.
  struct TextView {
    std::vector<String> lines;  // pre-wrapped lines
    int top = 0;                // first visible line
    int visibleLines = 6;
  };
  static void setupTextView(TextView &v, const String &text, int maxChars,
                            int visibleLines);
  static void drawTextView(const TextView &v, int x, int y, int lineHeight,
                           uint16_t color);
  /** Advance one line when scrolling is needed; false when text fits. */
  static bool advanceTextView(TextView &v);
  /** Repaint ONLY the scrollable text region of its screen. */
  static void repaintResponseText();
  static void repaintErrorText();
  /** Print text with hard horizontal clipping (classic font: 6*size/char) —
   *  glyphs that would stick out of [winX, winX+winW) are skipped, so no
   *  pixel ever lands outside the window (the marquee card interior). */
  static void printClippedH(const String &text, int startX, int y, int size,
                            int winX, int winW, uint16_t color);
  // Active scrollable views (conversation response / error message).
  static TextView s_responseView;
  static TextView s_errorView;
  /** Repaint one marquee frame of the reminder subject (SCHEDULED screen). */
  static void drawReminderMarquee();
  /** Advance the marquee offset if the subject overflows (called from tick). */
  static void tickReminderMarquee();

  // ─── Partial-redraw support (flicker reduction) ──────────────────────────
  /** Bottom status line text of the IDLE screen (single source of truth). */
  static String idleBottomText();
  /** Repaint IDLE rows that change over time, ONLY when they actually
   *  changed — replaces the previous full-screen idle redraw that fired
   *  every 10 s (a major flicker source). forceAll repaints everything. */
  static void refreshIdleText(bool forceAll);

  /** Serializes ALL TFT access: the conversation task, mic task, network
   *  task (toasts) and the main loop can all enter DisplayManager at the
   *  same time; without this, interleaved partial draws race on the shared
   *  SPI controller and produce torn/flashing frames. Every public entry
   *  takes this recursive mutex for the whole draw sequence. */
  static SemaphoreHandle_t s_drawMutex;

  /** DisplayGuard (cpp-internal RAII lock) takes/gives s_drawMutex on
   *  behalf of every public entry point. */
  friend class DisplayGuard;
};
