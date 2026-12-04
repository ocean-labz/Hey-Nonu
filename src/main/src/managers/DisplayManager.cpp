/**
 * DisplayManager.cpp — ST7735 TFT display management.
 * See: docs/FIRMWARE_DESIGN.md §4.4, docs/HARDWARE.md §2.5
 *
 * All animations are non-blocking and redraw only their small animation region.
 *
 * Flicker/concurrency model (see docs update + task report):
 *  • Every public entry is serialized by a recursive FreeRTOS mutex — the
 *    conversation task, mic task, network task (toasts) and the main loop
 *    can all draw; without serialization their partial draws race on the
 *    shared SPI controller and produce torn/flashing frames.
 *  • Screens that persist for a long time (IDLE) update only the changed
 *    rows; nothing repaints the whole screen periodically anymore.
 *  • Long text (AI responses, errors, media names) goes through the shared
 *    word-wrap + scrollable TextView helper instead of per-screen hacks.
 */

#include "DisplayManager.h"
#include "AudioManager.h"
#include "src/config/pins.h"
#include "src/config/defaults.h"
#include "src/assets/logo_oceanlabz.h"
#include "src/assets/listening_emoji.h"
#include "src/utils/logger.h"

#include <SPI.h>
#include <math.h>
#include <esp_system.h>  // esp_random()
#include <esp_attr.h>    // RTC_DATA_ATTR

static SPIClass tftSPI(FSPI);
Adafruit_ST7735 *DisplayManager::s_tft = nullptr;
Screen DisplayManager::s_currentScreen = Screen::BOOT;
int DisplayManager::s_brightness = DEFAULT_BRIGHTNESS;
String DisplayManager::s_toastMessage = "";
unsigned long DisplayManager::s_toastUntil = 0;
String DisplayManager::s_bootStage = "";
String DisplayManager::s_bootDetail = "";
String DisplayManager::s_idleTime = "--:--";
String DisplayManager::s_deviceName = "HeyNonu";
String DisplayManager::s_playTitle = "";
String DisplayManager::s_playTopic = "";
String DisplayManager::s_playMode = "single";
String DisplayManager::s_operationName = "";
String DisplayManager::s_errorMessage = "";
// Reminder screen state: subject shown with a horizontal marquee so subjects
// longer than the display can still be read in full while the alert plays.
String DisplayManager::s_reminderSubject = "";
int DisplayManager::s_reminderScrollX = 0;
int DisplayManager::s_progress = 0;
bool DisplayManager::s_dashboardOnline = false;
bool DisplayManager::s_wifiOnline = false;
bool DisplayManager::s_sdOnline = false;
int DisplayManager::s_rssi = 0;
unsigned long DisplayManager::s_lastAnimationMs = 0;
unsigned long DisplayManager::s_lastProgressMs = 0;
uint8_t DisplayManager::s_animationFrame = 0;
unsigned long DisplayManager::s_recordingStartMs = 0;
uint32_t DisplayManager::s_recordingShownSecs = 0;
bool DisplayManager::s_conversationThinking = false;
SemaphoreHandle_t DisplayManager::s_drawMutex = nullptr;

// RGB565 palette.
static const uint16_t COLOR_BG       = ST7735_BLACK;
static const uint16_t COLOR_TEXT     = ST7735_WHITE;
static const uint16_t COLOR_PRIMARY  = 0x4F69;
static const uint16_t COLOR_PRIMARY2 = 0x2D34;
static const uint16_t COLOR_ACCENT   = ST7735_YELLOW;
static const uint16_t COLOR_SUCCESS  = ST7735_GREEN;
static const uint16_t COLOR_ERROR    = ST7735_RED;
static const uint16_t COLOR_MUTED    = 0x8410;
static const uint16_t COLOR_BAR_BG   = 0x2104;
static const uint16_t COLOR_CYAN     = 0x05FF;

// ─── Flicker-reduction / text-view state (cpp-internal) ─────────────────────
// Draw serialization: recursive so public functions may call each other.
class DisplayGuard {
public:
  DisplayGuard() {
    if (DisplayManager::s_drawMutex)
      xSemaphoreTakeRecursive(DisplayManager::s_drawMutex, portMAX_DELAY);
  }
  ~DisplayGuard() {
    if (DisplayManager::s_drawMutex)
      xSemaphoreGiveRecursive(DisplayManager::s_drawMutex);
  }
};

// Scrollable wrapped-text views (reset whenever a new message is shown).
// Type is the private nested DisplayManager::TextView (declared in the
// header); the instances are class static members, defined below.
DisplayManager::TextView DisplayManager::s_responseView;  // starts static (fits)
DisplayManager::TextView DisplayManager::s_errorView;
static unsigned long s_lastTextScrollMs = 0;  // text scroll has its own clock

// Boot stages after the first one redraw only the stage card (no full clear).
static bool s_bootHeaderDrawn = false;

// Last-drawn caches so periodic updates repaint ONLY changed rows.
static String s_lastIdleStatusKey = "";
static String s_lastIdleClock = "";
static String s_lastIdleDevice = "";
static String s_lastIdleBottom = "";
static String s_lastPlayTime = "";  // NOW PLAYING "m:ss / m:ss" line

// Reminder marquee card geometry (shared by draw + tick so the "fits"
// decision and the clip window can never drift apart).
static const int REMINDER_CARD_X = 5;
static const int REMINDER_CARD_Y = 48;
static const int REMINDER_CARD_W = TFT_HEIGHT - 10;  // 150 (rotation 1)
static const int REMINDER_CARD_H = 34;
static const int REMINDER_PAD   = 5;
static const int REMINDER_WIN_X = REMINDER_CARD_X + REMINDER_PAD;          // 10
static const int REMINDER_WIN_W = REMINDER_CARD_W - 2 * REMINDER_PAD;      // 140

/** Word-wrap at word boundaries (shared text layout — see bottom of file). */
static std::vector<String> wrapWordsImpl(const String &text, int maxChars);

/** RAII-free brightness application through LCD PWM. */
static void applyDuty(int duty) {
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcWrite(TFT_BL, duty);
#else
  ledcWrite(0, duty);
#endif
}

void DisplayManager::begin() {
  if (s_drawMutex == nullptr) {
    s_drawMutex = xSemaphoreCreateRecursiveMutex();
  }
  tftSPI.begin(TFT_CLK, TFT_MISO, TFT_MOSI, TFT_CS);
  s_tft = new Adafruit_ST7735(&tftSPI, TFT_CS, TFT_DC, TFT_RST);
  s_tft->initR(INITR_BLACKTAB);
  s_tft->setRotation(1);
  s_tft->fillScreen(COLOR_BG);

  pinMode(TFT_BL, OUTPUT);
  // First apply goes straight to the target duty (no ramp from an unknown
  // previous value); later changes ramp — see setBrightness().
  s_brightness = DEFAULT_BRIGHTNESS;
  DisplayGuard g;
  static bool ledcConfigured = false;
  const int LEDC_CHANNEL = 0;
  const int LEDC_FREQ = 5000;
  const int LEDC_RES = 8;
  if (!ledcConfigured) {
#if ESP_ARDUINO_VERSION_MAJOR >= 3
    ledcAttach(TFT_BL, LEDC_FREQ, LEDC_RES);
#else
    ledcSetup(LEDC_CHANNEL, LEDC_FREQ, LEDC_RES);
    ledcAttachPin(TFT_BL, LEDC_CHANNEL);
#endif
    ledcConfigured = true;
  }
  applyDuty(map(s_brightness, 0, 100, 0, 255));
  LOG_I(LOG_TAG_DISPLAY, "TFT initialized: %dx%d, rotation=1", TFT_WIDTH, TFT_HEIGHT);
}

void DisplayManager::tick() {
  DisplayGuard g;
  unsigned long now = millis();
  if (s_toastMessage.length() > 0 && (long)(now - s_toastUntil) >= 0) {
    clearToast();
  }
  if (!s_tft) return;

  // Progress and animation have independent clocks. A delayed main-loop pass
  // catches up from decoder state instead of coupling progress to animation.
  if (s_currentScreen == Screen::NOW_PLAYING && now - s_lastProgressMs >= 250) {
    s_lastProgressMs = now;
    drawPlaybackProgress();
  }

  // Scrollable text (AI response / error): only when the wrapped text
  // overflows its window. Non-blocking, own clock, repaints just the text
  // region — audio, buttons and tool calls are never delayed by it.
  if (now - s_lastTextScrollMs >= 300) {
    s_lastTextScrollMs = now;
    if (s_currentScreen == Screen::CONVERSATION && !s_conversationThinking) {
      if (advanceTextView(s_responseView)) repaintResponseText();
    } else if (s_currentScreen == Screen::ERROR_STATE) {
      if (advanceTextView(s_errorView)) repaintErrorText();
    }
  }

  // Recording timer: repaints only the MM:SS row, and only when the shown
  // second changes. Checked every tick so it updates on the second boundary.
  if (s_currentScreen == Screen::AI_RECORDING) {
    updateRecordingDuration(now - s_recordingStartMs);
  }

  if (now - s_lastAnimationMs < 180) return;
  s_lastAnimationMs = now;
  s_animationFrame++;

  if (s_currentScreen == Screen::NOW_PLAYING) drawPlaybackAnimation();
  else if (s_currentScreen == Screen::SCHEDULED) tickReminderMarquee();
  else if (s_currentScreen == Screen::DASHBOARD_OFFLINE) drawOfflineAnimation();
  else if (s_currentScreen == Screen::PAIRED) {
    s_tft->fillCircle(TFT_HEIGHT / 2, 56, 40, COLOR_BG);
    drawMascot(TFT_HEIGHT / 2, 55, COLOR_ACCENT, true, false);
    int radius = 35 + (s_animationFrame % 3);
    s_tft->drawCircle(TFT_HEIGHT / 2, 55, radius, COLOR_PRIMARY);
  }
}

void DisplayManager::setScreen(Screen screen) {
  if (s_currentScreen == screen) return;
  s_currentScreen = screen;
  s_lastAnimationMs = millis();
  s_lastProgressMs = millis();
  s_lastTextScrollMs = millis();
  s_animationFrame = 0;
  LOG_D(LOG_TAG_DISPLAY, "Screen changed: %d", (int)screen);
}

Screen DisplayManager::getScreen() { return s_currentScreen; }

void DisplayManager::setBrightness(int percent) {
  int target = constrain(percent, 0, 100);
  static int lastAppliedDuty = -1;  // -1 = not applied yet (begin() below)
  int duty = map(target, 0, 100, 0, 255);

  DisplayGuard g;
  static bool ledcConfigured = false;
  const int LEDC_FREQ = 5000;
  const int LEDC_RES = 8;
  if (!ledcConfigured) {
#if ESP_ARDUINO_VERSION_MAJOR >= 3
    ledcAttach(TFT_BL, LEDC_FREQ, LEDC_RES);
#else
    ledcSetup(0, LEDC_FREQ, LEDC_RES);
    ledcAttachPin(TFT_BL, 0);
#endif
    ledcConfigured = true;
  }

  if (lastAppliedDuty < 0 || duty == lastAppliedDuty) {
    s_brightness = target;
    applyDuty(duty);
    lastAppliedDuty = duty;
    return;
  }

  // Brightness changes (dim on idle, wake, dashboard setting) ramp over a
  // few PWM steps so waking the display is a smooth brighten instead of a
  // hard blink. One-shot, ≤ ~30 ms total — never part of a busy screen loop.
  const int steps = 6;
  for (int i = 1; i <= steps; ++i) {
    applyDuty(lastAppliedDuty + (duty - lastAppliedDuty) * i / steps);
    delay(4);  // worst case 24 ms, only when the level actually changes
  }
  s_brightness = target;
  lastAppliedDuty = duty;
}

int DisplayManager::getBrightness() {
  return s_brightness;
}

void DisplayManager::showToast(const String &message, unsigned long durationMs) {
  DisplayGuard g;
  // The thinking face has no toast slot. A toast drawn here would overwrite the
  // BOOT hint, and its later clear would blank that row. Drop it.
  if (s_currentScreen == Screen::CONVERSATION && s_conversationThinking) return;
  s_toastMessage = message;
  s_toastUntil = millis() + durationMs;
  drawToast();
}

// Boot splash: OceanLabz logo across the top of the startup screens. Only the
// boot sequence (showBoot / showBootStage) draws it; the home screen and the
// other screens never do.
static const int BOOT_LOGO_Y = 4;     // logo rows 4..83 (80 px square)
static const int BOOT_TITLE_Y = 88;   // "HeyNonu" title rows 88..103
static const int BOOT_STATUS_Y = 110; // stage line, size 1 (rows 110..117)
static const int BOOT_DETAIL_Y = 119; // detail line, size 1 (rows 119..126)

// Light, saturated palette for the boot logo (RGB888). Pastels with low
// saturation read as grey once scaled by pixel brightness, so every entry keeps
// a full-intensity channel. One entry is picked per boot.
static const uint8_t BOOT_LOGO_PALETTE[][3] = {
  {120, 200, 255},  // light blue
  {120, 255, 180},  // mint green
  {200, 150, 255},  // lavender
  {255, 140, 200},  // soft pink
  {100, 255, 255},  // light cyan
  {255, 200, 130},  // peach
  {255, 240, 120},  // soft yellow
};
static const uint8_t BOOT_LOGO_PALETTE_N = sizeof(BOOT_LOGO_PALETTE) / sizeof(BOOT_LOGO_PALETTE[0]);
// Source luminance that maps to full palette intensity (see drawBootLogo).
static const uint32_t BOOT_LOGO_LUM_FULL = 180;

// Last pick, kept in RTC memory so a restart avoids repeating it (RTC memory
// survives a software reset; after a power cut the value is garbage and the
// range check below handles it).
RTC_DATA_ATTR static uint8_t s_bootLogoLastIdx = 0xFF;
static uint8_t s_bootLogoIdx = 0;
static bool s_bootLogoIdxChosen = false;

static uint8_t pickBootLogoColor() {
  uint8_t idx = (uint8_t)(esp_random() % BOOT_LOGO_PALETTE_N);
  if (s_bootLogoLastIdx < BOOT_LOGO_PALETTE_N && idx == s_bootLogoLastIdx) {
    idx = (uint8_t)((idx + 1) % BOOT_LOGO_PALETTE_N);
  }
  s_bootLogoLastIdx = idx;
  return idx;
}

// Draws the logo tinted with the boot colour. Each pixel's brightness scales
// the palette colour, so the shape and shading stay intact and the black
// background stays black. Rows go through a small buffer (no full-logo copy).
static void drawBootLogo(Adafruit_ST7735 *tft) {
  if (!s_bootLogoIdxChosen) {  // chosen once per boot, reused for every paint
    s_bootLogoIdx = pickBootLogoColor();
    s_bootLogoIdxChosen = true;
  }
  const uint8_t *pal = BOOT_LOGO_PALETTE[s_bootLogoIdx];
  const int x = (TFT_HEIGHT - LOGO_OCEANLABZ_W) / 2;
  uint16_t row[LOGO_OCEANLABZ_W];
  for (int y = 0; y < LOGO_OCEANLABZ_H; y++) {
    const uint16_t *src = &LOGO_OCEANLABZ_PIXELS[y * LOGO_OCEANLABZ_W];
    for (int i = 0; i < LOGO_OCEANLABZ_W; i++) {
      uint32_t p = src[i];
      uint32_t r = ((p >> 11) & 0x1F) * 255 / 31;
      uint32_t g = ((p >> 5) & 0x3F) * 255 / 63;
      uint32_t b = (p & 0x1F) * 255 / 31;
      uint32_t lum = (r * 30 + g * 59 + b * 11) / 100;  // 0..255
      // The logo's mid tones sit around 60% brightness. Stretch them so they
      // reach full palette intensity; black stays black.
      lum = lum * 255 / BOOT_LOGO_LUM_FULL;
      if (lum > 255) lum = 255;
      uint32_t tr = pal[0] * lum / 255;
      uint32_t tg = pal[1] * lum / 255;
      uint32_t tb = pal[2] * lum / 255;
      row[i] = (uint16_t)(((tr >> 3) << 11) | ((tg >> 2) << 5) | (tb >> 3));
    }
    tft->drawRGBBitmap(x, BOOT_LOGO_Y + y, row, LOGO_OCEANLABZ_W, 1);
  }
}

void DisplayManager::showBoot(const String &version) {
  DisplayGuard g;
  setScreen(Screen::BOOT);
  s_bootHeaderDrawn = true;  // full paint included the logo
  s_tft->fillScreen(COLOR_BG);
  drawBootLogo(s_tft);
  drawCenteredText("HeyNonu", BOOT_TITLE_Y, 2, COLOR_ACCENT);
  drawCenteredText("v" + version, BOOT_STATUS_Y, 1, COLOR_MUTED);
}

void DisplayManager::showBootStage(const String &stage, const String &detail) {
  DisplayGuard g;
  bool wasBoot = (s_currentScreen == Screen::BOOT);
  setScreen(Screen::BOOT);
  s_bootStage = stage;
  s_bootDetail = detail;
  if (wasBoot && s_bootHeaderDrawn) {
    // Stage change on the already-painted boot screen: clear ONLY the
    // status-text band below the title — logo and title stay untouched
    // (no flicker between the setup stages).
    s_tft->fillRect(0, BOOT_STATUS_Y - 2, TFT_HEIGHT, TFT_WIDTH - (BOOT_STATUS_Y - 2), COLOR_BG);
  } else {
    s_tft->fillScreen(COLOR_BG);
    drawBootLogo(s_tft);
    drawCenteredText("HeyNonu", BOOT_TITLE_Y, 2, COLOR_ACCENT);
    s_bootHeaderDrawn = true;
  }
  // Plain text, no boxes or panels: small stage line, optional detail below.
  drawCenteredText(stage, BOOT_STATUS_Y, 1, COLOR_TEXT);
  if (detail.length() > 0) drawCenteredText(detail, BOOT_DETAIL_Y, 1, COLOR_MUTED);
}

void DisplayManager::showSetup(const String &apSsid, const String &apIP) {
  DisplayGuard g;
  setScreen(Screen::SETUP);
  s_tft->fillScreen(COLOR_BG);
  drawCenteredText("Wi-Fi Setup", 12, 2, COLOR_PRIMARY);
  drawWrappedText("Connect to:", 10, 42, 24, 1, COLOR_TEXT, 12);
  drawWrappedText(apSsid, 10, 56, 24, 1, COLOR_ACCENT, 12);
  drawWrappedText("Open browser:", 10, 76, 24, 1, COLOR_TEXT, 12);
  drawWrappedText("http://" + apIP, 10, 90, 24, 1, COLOR_ACCENT, 12);
}

void DisplayManager::showPairing(const String &deviceName, const String &deviceId, const String &otp) {
  DisplayGuard g;
  setScreen(Screen::PAIRING);
  s_deviceName = deviceName;
  s_tft->fillScreen(COLOR_BG);
  drawCenteredText("Pair Device", 4, 2, COLOR_PRIMARY);
  drawCenteredText(deviceName, 27, 1, COLOR_TEXT);
  drawCenteredText(deviceId, 39, 1, COLOR_MUTED);
  drawCenteredText("Enter this code", 56, 1, COLOR_MUTED);
  drawCenteredText(otp, 70, 4, COLOR_ACCENT);
}

void DisplayManager::showPaired() {
  DisplayGuard g;
  setScreen(Screen::PAIRED);
  s_bootHeaderDrawn = false;  // boot header no longer on screen
  s_tft->fillScreen(COLOR_BG);
  drawMascot(TFT_HEIGHT / 2, 55, COLOR_ACCENT, true, false);
  drawCenteredText("Paired!", 99, 2, COLOR_SUCCESS);
  drawCenteredText("Ready to learn", 117, 1, COLOR_MUTED);
}

void DisplayManager::showConnected() {
  DisplayGuard g;
  setScreen(Screen::PAIRED);
  s_bootHeaderDrawn = false;  // boot header no longer on screen
  s_tft->fillScreen(COLOR_BG);
  drawMascot(TFT_HEIGHT / 2, 52, COLOR_ACCENT, true, false);
  drawCenteredText("Connected", 95, 2, COLOR_SUCCESS);
  drawCenteredText("Ready to play", 115, 1, COLOR_TEXT);
}

void DisplayManager::showConnecting(const String &message) {
  DisplayGuard g;
  setScreen(Screen::CONNECTING);
  s_tft->fillScreen(COLOR_BG);
  drawCenteredText("OceanLabz", 18, 2, COLOR_PRIMARY);
  drawCenteredText(message, 54, 2, COLOR_TEXT);
  drawCenteredText("Please wait", 84, 1, COLOR_MUTED);
  s_tft->drawCircle(TFT_HEIGHT / 2, 108, 5, COLOR_ACCENT);
}

void DisplayManager::showIdle(const String &time, int rssi, bool sdOk, bool wifiOk) {
  showIdle(time, rssi, sdOk, wifiOk, s_dashboardOnline, s_deviceName);
}

void DisplayManager::showIdle(const String &time, int rssi, bool sdOk, bool wifiOk,
                              bool dashboardOk, const String &deviceName) {
  DisplayGuard g;
  setScreen(Screen::IDLE);
  s_idleTime = time.length() > 0 ? time : "--:--";
  s_rssi = rssi;
  s_sdOnline = sdOk;
  s_wifiOnline = wifiOk;
  s_dashboardOnline = dashboardOk;
  if (deviceName.length() > 0) s_deviceName = deviceName;
  redrawIdle();
}

void DisplayManager::updateIdleStatus(const String &time, int rssi, bool sdOk,
                                      bool wifiOk, bool dashboardOk) {
  DisplayGuard g;
  s_idleTime = time.length() > 0 ? time : "--:--";
  s_rssi = rssi;
  s_sdOnline = sdOk;
  s_wifiOnline = wifiOk;
  s_dashboardOnline = dashboardOk;
  // Periodic 10 s refresh: repaint only rows that actually changed.
  refreshIdleText(false);
}

void DisplayManager::returnToIdle() {
  DisplayGuard g;
  setScreen(Screen::IDLE);
  redrawIdle();
}

void DisplayManager::setDashboardStatus(bool online) {
  DisplayGuard g;
  s_dashboardOnline = online;
  refreshIdleText(false);
}

void DisplayManager::showButtonFeedback() {
  if (!s_tft) return;
  DisplayGuard g;
  // A small immediate flash gives tactile confirmation before the listening view.
  // Yellow accent — the same character color the next screen shows.
  s_tft->fillCircle(TFT_HEIGHT / 2, 50, 34, COLOR_ACCENT);
  drawCenteredText("Ready!", 91, 2, COLOR_ACCENT);
}

// Listening emoji: the original listening.png (embedded RGB565, see
// listening_emoji.h). Yellow face matches the home smiley (COLOR_ACCENT); the
// background is black, so the bitmap blends into the screen. Centred
// horizontally between the status bar and the captions.
static void drawListeningEmoji(Adafruit_ST7735 *tft) {
  const int x = (TFT_HEIGHT - LISTENING_EMOJI_W) / 2;
  const int y = 18;
  tft->drawRGBBitmap(x, y, LISTENING_EMOJI, LISTENING_EMOJI_W, LISTENING_EMOJI_H);
}

// Thinking face: same head, size and colours as the listening face so the two
// screens read as one character. Eyes glance up-left, one brow is raised, the
// mouth is a small pensive line and a hand rests on the chin. Drawn once per
// thinking screen; nothing animates, so nothing flickers.
static void drawThinkingFace(Adafruit_ST7735 *tft, int cx, int cy) {
  tft->fillCircle(cx, cy, 27, COLOR_ACCENT);
  // Brows: left raised, right lowered.
  tft->drawLine(cx - 14, cy - 18, cx - 5, cy - 18, COLOR_BG);
  tft->drawLine(cx - 14, cy - 17, cx - 5, cy - 17, COLOR_BG);
  tft->drawLine(cx + 5, cy - 14, cx + 14, cy - 15, COLOR_BG);
  tft->drawLine(cx + 5, cy - 13, cx + 14, cy - 14, COLOR_BG);
  // Eyes with the shine in the upper-left, so they look up-left.
  tft->fillCircle(cx - 9, cy - 5, 4, COLOR_BG);
  tft->fillCircle(cx + 9, cy - 5, 4, COLOR_BG);
  tft->fillCircle(cx - 11, cy - 8, 1, COLOR_TEXT);
  tft->fillCircle(cx + 7, cy - 8, 1, COLOR_TEXT);
  // Pensive mouth: short line, offset to the right.
  tft->drawLine(cx - 3, cy + 11, cx + 5, cy + 11, COLOR_BG);
  tft->drawLine(cx - 3, cy + 12, cx + 5, cy + 12, COLOR_BG);
  // Hand on the chin: a small outlined bump on the lower-right of the head.
  tft->fillCircle(cx + 17, cy + 20, 6, COLOR_BG);
  tft->fillCircle(cx + 17, cy + 20, 5, COLOR_ACCENT);
}

void DisplayManager::showListening() {
  DisplayGuard g;
  setScreen(Screen::LISTENING);
  s_tft->fillScreen(COLOR_BG);
  drawStatusBar(s_rssi, s_sdOnline, s_wifiOnline, s_dashboardOnline);
  drawListeningEmoji(s_tft);
  drawCenteredText("Listening...", 102, 2, COLOR_CYAN);
  drawCenteredText("Speak now or press BOOT", 119, 1, COLOR_MUTED);
}

// ─── AI recording screen (reference: recordingidea.jpg) ─────────────────────
// Navy background, dark disc with a gradient glow ring, green microphone.
// Everything here is painted once on entry, except the MM:SS readout.
static const uint16_t COLOR_REC_BG = 0x1085;  // RGB(18,16,46) navy
static const int REC_CY = 57;                 // ring/mic centre (below status bar)
static const int REC_TIME_Y = 73;             // MM:SS row, inside the disc

static uint16_t recToRgb565(uint8_t r, uint8_t g, uint8_t b) {
  return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
}

// Gradient stops around the ring, angle in degrees (0 = right, 90 = down).
struct RecRingStop {
  int deg;
  uint8_t r, g, b;
};
static const RecRingStop kRecRingStops[] = {
    {0, 0xB0, 0x2A, 0x9E},    // right: magenta
    {60, 0x8E, 0x24, 0xAA},   // lower right: purple
    {180, 0x3A, 0x7B, 0xD5},  // left: blue
    {230, 0x3D, 0xBE, 0x5A},  // upper left: green
    {290, 0x3D, 0xBE, 0x5A},  // top: green
    {330, 0xB0, 0x2A, 0x9E},  // upper right: magenta
    {360, 0xB0, 0x2A, 0x9E},
};

static void recRingRgbAt(int deg, uint8_t out[3]) {
  const size_t n = sizeof(kRecRingStops) / sizeof(kRecRingStops[0]);
  for (size_t i = 0; i + 1 < n; i++) {
    const RecRingStop &a = kRecRingStops[i];
    const RecRingStop &b = kRecRingStops[i + 1];
    if (deg >= a.deg && deg <= b.deg) {
      float t = (float)(deg - a.deg) / (float)(b.deg - a.deg);
      out[0] = (uint8_t)(a.r + (b.r - a.r) * t);
      out[1] = (uint8_t)(a.g + (b.g - a.g) * t);
      out[2] = (uint8_t)(a.b + (b.b - a.b) * t);
      return;
    }
  }
  out[0] = kRecRingStops[0].r;
  out[1] = kRecRingStops[0].g;
  out[2] = kRecRingStops[0].b;
}

// Paints a ring between rIn and rOut as 6-degree gradient segments.
// alpha blends the ring colour over the navy background (1.0 = full colour).
static void drawRecGradientRing(Adafruit_ST7735 *tft, int cx, int cy, int rIn, int rOut,
                                float alpha) {
  const float kDeg2Rad = 3.14159265f / 180.0f;
  const uint8_t bgR = 18, bgG = 16, bgB = 46;
  for (int deg = 0; deg < 360; deg += 6) {
    uint8_t c[3];
    recRingRgbAt(deg + 3, c);
    uint16_t color = recToRgb565(
        (uint8_t)(bgR + (c[0] - bgR) * alpha), (uint8_t)(bgG + (c[1] - bgG) * alpha),
        (uint8_t)(bgB + (c[2] - bgB) * alpha));
    float a0 = deg * kDeg2Rad;
    float a1 = (deg + 6) * kDeg2Rad;
    int x0i = cx + (int)lroundf(rIn * cosf(a0)), y0i = cy + (int)lroundf(rIn * sinf(a0));
    int x1i = cx + (int)lroundf(rOut * cosf(a0)), y1i = cy + (int)lroundf(rOut * sinf(a0));
    int x2i = cx + (int)lroundf(rOut * cosf(a1)), y2i = cy + (int)lroundf(rOut * sinf(a1));
    int x3i = cx + (int)lroundf(rIn * cosf(a1)), y3i = cy + (int)lroundf(rIn * sinf(a1));
    tft->fillTriangle(x0i, y0i, x1i, y1i, x2i, y2i, color);
    tft->fillTriangle(x0i, y0i, x2i, y2i, x3i, y3i, color);
  }
}

// Microphone glyph: rounded capsule, U-shaped holder, stem and base.
static void drawRecMic(Adafruit_ST7735 *tft, int cx, int cy, uint16_t capColor,
                       uint16_t holderColor) {
  // U holder: two-pixel ring centred on (cx, cy-3), upper half erased.
  tft->drawCircle(cx, cy - 3, 9, holderColor);
  tft->drawCircle(cx, cy - 3, 8, holderColor);
  tft->fillRect(cx - 11, cy - 15, 22, 12, COLOR_REC_BG);
  tft->fillRoundRect(cx - 5, cy - 14, 10, 17, 5, capColor);
  tft->fillRect(cx - 1, cy + 6, 2, 5, holderColor);
  tft->fillRect(cx - 5, cy + 11, 10, 2, holderColor);
}

void DisplayManager::showRecording(const String &message) {
  DisplayGuard g;
  setScreen(Screen::AI_RECORDING);
  // Full paint happens once here. tick() then repaints only the MM:SS row,
  // and only when the displayed second changes.
  s_recordingStartMs = millis();
  s_recordingShownSecs = 0;
  s_tft->fillScreen(COLOR_REC_BG);
  drawStatusBar(s_rssi, s_sdOnline, s_wifiOnline, s_dashboardOnline);
  const int cx = TFT_HEIGHT / 2;
  drawRecGradientRing(s_tft, cx, REC_CY, 35, 38, 0.35f);  // soft outer glow
  drawRecGradientRing(s_tft, cx, REC_CY, 30, 35, 1.0f);   // main gradient ring
  s_tft->fillCircle(cx, REC_CY, 30, COLOR_REC_BG);         // dark disc
  drawRecMic(s_tft, cx, REC_CY, recToRgb565(0x3D, 0xBE, 0x5A),
             recToRgb565(0x3F, 0xB0, 0x8E));
  drawCenteredText("00:00", REC_TIME_Y, 1, COLOR_TEXT);
  drawCenteredText(message, 100, 2, COLOR_TEXT);
  drawCenteredText("Release BOOT to stop", 118, 1, COLOR_MUTED);
}

void DisplayManager::updateRecordingDuration(uint32_t durationMs) {
  DisplayGuard g;
  if (s_currentScreen != Screen::AI_RECORDING) return;
  uint32_t seconds = durationMs / 1000;
  if (seconds == s_recordingShownSecs) return;
  s_recordingShownSecs = seconds;
  // Repaint only the time row inside the disc; the rest stays static.
  s_tft->fillRect(TFT_HEIGHT / 2 - 16, REC_TIME_Y - 1, 32, 10, COLOR_REC_BG);
  uint32_t minutes = seconds / 60;
  seconds %= 60;
  String timeStr = (minutes < 10 ? "0" : "") + String(minutes) + ":" +
                   (seconds < 10 ? "0" : "") + String(seconds);
  drawCenteredText(timeStr, REC_TIME_Y, 1, COLOR_TEXT);
}

void DisplayManager::showNowPlaying(const String &title, const String &topic, const String &mode) {
  DisplayGuard g;
  setScreen(Screen::NOW_PLAYING);
  s_playTitle = title;
  s_playTopic = topic;
  s_playMode = mode;
  s_progress = 0;
  s_lastPlayTime = "0:00 / --:--";  // matches the line painted right below
  s_tft->fillScreen(COLOR_BG);
  s_tft->fillRect(0, 0, TFT_HEIGHT, 20, COLOR_PRIMARY);
  s_tft->setTextSize(1);
  s_tft->setTextColor(COLOR_TEXT);
  s_tft->setCursor(5, 6);
  s_tft->print("NOW PLAYING");

  // Title card: word-wrapped into two bounded lines (no mid-word breaks),
  // leaving a dedicated animation column on the right.
  s_tft->drawRoundRect(5, 25, 108, 42, 4, COLOR_PRIMARY2);
  std::vector<String> titleLines = wrapWordsImpl(title, 15);
  String firstLine = titleLines.size() > 0 ? titleLines[0] : "";
  String secondLine = titleLines.size() > 1 ? titleLines[1] : "";
  if (titleLines.size() > 2) {
    // 3+ wrapped lines do not fit the card — keep line 2 readable and mark
    // the continuation so the tail is not silently dropped.
    secondLine = secondLine.substring(0, 12) + "...";
  }
  s_tft->setTextSize(1);
  s_tft->setTextColor(COLOR_TEXT);
  s_tft->setCursor(10, 35);
  s_tft->print(firstLine);
  if (secondLine.length() > 0) {
    s_tft->setCursor(10, 51);
    s_tft->print(secondLine);
  }

  s_tft->setTextSize(1);
  s_tft->setTextColor(COLOR_MUTED);
  s_tft->setCursor(7, 75);
  s_tft->print(ellipsize(topic.length() ? topic : "Story time", 23));
  s_tft->setCursor(7, 88);
  s_tft->print("Playing | " + ellipsize(mode.length() ? mode : "single", 13));
  drawProgressBar(7, 103, TFT_HEIGHT - 14, 7, 0, COLOR_ACCENT);
  s_tft->setCursor(7, 116);
  s_tft->setTextColor(COLOR_MUTED);
  s_tft->print("0:00 / --:--");
}

void DisplayManager::showMediaNotFound(const String &name) {
  showError("Media not found", name);
}

// ─── AI reminder screen ──────────────────────────────────────────────────────

void DisplayManager::showReminder(const String &subject) {
  if (!s_tft) return;
  DisplayGuard g;
  setScreen(Screen::SCHEDULED);
  // Graceful subjects: empty/missing → a friendly generic text; everything is
  // single-line-scrolled below, so length never overflows the layout.
  // (WString::trim() mutates in place and returns void, so a local copy is
  // needed instead of chaining trim() on a const reference.)
  String cleanSubject = subject;
  cleanSubject.trim();
  s_reminderSubject = cleanSubject.length() > 0 ? cleanSubject : "Time's up!";
  // Start the marquee from field 0 so a short subject reads immediately
  // (static when it fits in the text window), long ones begin scrolling.
  s_reminderScrollX = 0;

  s_tft->fillScreen(COLOR_BG);
  drawStatusBar(s_rssi, s_sdOnline, s_wifiOnline, s_dashboardOnline);

  // Heading: bell glyph + REMINDER label, same primary-bar language as the
  // NOW PLAYING header.
  s_tft->fillRect(0, 20, TFT_HEIGHT, 22, COLOR_PRIMARY);
  s_tft->setTextSize(2);
  s_tft->setTextColor(COLOR_ACCENT);
  s_tft->setCursor(8, 33);
  s_tft->print("\x03");  // Adafruit standard font bell-ish glyph
  s_tft->setTextColor(COLOR_TEXT);
  s_tft->setCursor(30, 34);
  s_tft->print("REMINDER");

  // Subject window: bordered card matching the NOW PLAYING title card.
  s_tft->drawRoundRect(REMINDER_CARD_X, REMINDER_CARD_Y, REMINDER_CARD_W, REMINDER_CARD_H, 4, COLOR_PRIMARY2);

  // Prompt pinned below the subject window; the marquee only repaints the
  // card interior each frame so this text stays stable.
  s_tft->setTextSize(1);
  s_tft->setTextColor(COLOR_MUTED);
  s_tft->setCursor(12, 96);
  s_tft->print("Press BOOT when done");

  // Draw the first marquee frame immediately (no 180 ms blank gap).
  drawReminderMarquee();
}

void DisplayManager::drawReminderMarquee() {
  if (!s_tft) return;
  // Interior clip window of the card: every glyph drawn below is guaranteed
  // to land inside it (printClippedH skips partial glyphs), so the card
  // border, heading and prompt are never overwritten by scrolling text.
  const int winY = REMINDER_CARD_Y + 1;
  const int winH = REMINDER_CARD_H - 2;

  // Newline guard: an embedded newline would mis-render on the single
  // marquee line (trim() strips edges only).
  s_reminderSubject.replace("\n", " ");

  s_tft->setTextSize(1);  // measure with the size the text is drawn at
  int16_t x1, y1; uint16_t w, h;
  s_tft->getTextBounds(s_reminderSubject, 0, 0, &x1, &y1, &w, &h);
  int textW = (int)w;
  int cy = REMINDER_CARD_Y + REMINDER_CARD_H / 2 - 4;

  // Clear the interior, then draw inside the clip window only.
  s_tft->fillRect(REMINDER_WIN_X, winY, REMINDER_WIN_W, winH, COLOR_BG);

  if (textW <= REMINDER_WIN_W) {
    // Short subject: draw statically, centered in the card (classic font is
    // monospace: 6 px per char at size 1).
    int totalW = (int)s_reminderSubject.length() * 6;
    int sx = REMINDER_CARD_X + (REMINDER_CARD_W - totalW) / 2;
    printClippedH(s_reminderSubject, sx, cy, 1, REMINDER_WIN_X, REMINDER_WIN_W, COLOR_TEXT);
    return;
  }

  // Long subject: marquee. The text is rendered into the clipped card
  // interior: we draw the string shifted left by s_reminderScrollX px and
  // repeat the head after a gap once the tail passes, giving a continuous
  // carousel. Clipping guarantees writes stay inside the card interior.
  const int gap = 14;  // px between end and repeated head
  int loopW = textW + gap;
  int offset = s_reminderScrollX % loopW;  // always 0..loopW-1

  for (int copy = 0; copy < 2; ++copy) {
    int tx = REMINDER_CARD_X + REMINDER_PAD - offset + copy * loopW;
    // Only render this copy when any whole glyph overlaps the clip window.
    if (tx + textW >= REMINDER_WIN_X && tx <= REMINDER_WIN_X + REMINDER_WIN_W) {
      printClippedH(s_reminderSubject, tx, cy, 1, REMINDER_WIN_X, REMINDER_WIN_W, COLOR_TEXT);
    }
  }
}

void DisplayManager::tickReminderMarquee() {
  if (s_currentScreen != Screen::SCHEDULED) return;
  if (s_reminderSubject.length() == 0) return;
  // Advance 3 px every ~180 ms (shared animation clock) — smooth and slow.
  s_tft->setTextSize(1);
  int16_t x1, y1; uint16_t w = 0, h = 0;
  s_tft->getTextBounds(s_reminderSubject, 0, 0, &x1, &y1, &w, &h);
  if ((int)w <= REMINDER_WIN_W) return;  // fits statically — no ticking
  s_reminderScrollX += 3;
  drawReminderMarquee();
}

// ─── Normal AI conversation (Slice 1) ────────────────────────────────────────
// Cyan family matches the LISTENING visual language so the child reads it as
// the same interaction. The THINKING phase animates in the mascot region only.
// The RESPONDING phase shows the FULL AI response through the shared
// word-wrap + TextView scroller (no more 84-char ellipsis): the text area has
// room for 6 wrapped lines and scrolls line-by-line when longer.

void DisplayManager::showConversationThinking() {
  if (!s_tft) return;
  DisplayGuard g;
  // Idempotent: the STT stage and the conversation turn both request this
  // screen; repainting it a second time would blink.
  if (s_currentScreen == Screen::CONVERSATION && s_conversationThinking) return;
  setScreen(Screen::CONVERSATION);
  s_conversationThinking = true;
  // A toast left over from before the turn would expire onto this face and
  // blank the BOOT hint; the face has no toast slot, so drop it here.
  s_toastMessage = "";
  s_tft->fillScreen(COLOR_BG);
  drawStatusBar(s_rssi, s_sdOnline, s_wifiOnline, s_dashboardOnline);
  drawThinkingFace(s_tft, TFT_HEIGHT / 2, 50);
  drawCenteredText("Thinking...", 89, 2, COLOR_CYAN);
  drawCenteredText("Press BOOT to stop", 112, 1, COLOR_MUTED);
}

// ─── Display-only cleanup of AI reply text ──────────────────────────────────
// Only the TFT copy is normalised; the spoken TTS text stays the original reply.
// Pipeline: URL decode (once, only when the reply really is URL-encoded) →
// ASCII mapping of UTF-8 punctuation → Markdown / control-character cleanup.
static int displayHexValue(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

static String displayUrlDecodeOnce(const String &in) {
  bool hasEscape = false;
  for (int i = 0; i + 2 < (int)in.length(); i++) {
    if (in[i] == '%' && displayHexValue(in[i + 1]) >= 0 && displayHexValue(in[i + 2]) >= 0) {
      hasEscape = true;
      break;
    }
  }
  // A reply with no spaces but '+' separators is a form-encoded sentence.
  bool plusJoined = in.indexOf(' ') < 0 && in.indexOf('+') >= 0;
  if (!hasEscape && !plusJoined) return in;

  String out;
  out.reserve(in.length());
  for (int i = 0; i < (int)in.length(); i++) {
    char c = in[i];
    if (c == '%' && i + 2 < (int)in.length() && displayHexValue(in[i + 1]) >= 0 &&
        displayHexValue(in[i + 2]) >= 0) {
      out += (char)(displayHexValue(in[i + 1]) * 16 + displayHexValue(in[i + 2]));
      i += 2;
    } else if (c == '+') {
      out += ' ';
    } else {
      out += c;
    }
  }
  return out;
}

static String displayAsciiOnly(const String &in) {
  String out;
  out.reserve(in.length());
  const int n = (int)in.length();
  for (int i = 0; i < n; i++) {
    unsigned char c = in[i];
    if (c == '\r') continue;
    if (c == '\t') { out += ' '; continue; }
    if (c == '\n') { out += '\n'; continue; }
    if (c < 0x20 || c == 0x7F) continue;  // control characters
    if (c < 0x80) { out += (char)c; continue; }

    // UTF-8 multi-byte sequence: decode, then map what the classic font can draw.
    int extra = (c >= 0xF0) ? 3 : (c >= 0xE0) ? 2 : (c >= 0xC0) ? 1 : -1;
    if (extra < 0 || i + extra >= n) { out += '?'; continue; }
    uint32_t cp = c & (0x1F >> (extra - 1));
    bool ok = true;
    for (int k = 1; k <= extra; k++) {
      unsigned char cc = in[i + k];
      if ((cc & 0xC0) != 0x80) { ok = false; break; }
      cp = (cp << 6) | (cc & 0x3F);
    }
    if (!ok) { out += '?'; continue; }
    i += extra;
    switch (cp) {
      case 0x2018: case 0x2019: out += '\''; break;
      case 0x201C: case 0x201D: out += '"'; break;
      case 0x2013: case 0x2014: out += '-'; break;
      case 0x2026: out += "..."; break;
      case 0x00A0: out += ' '; break;
      default: out += '?'; break;
    }
  }
  return out;
}

static String displayStripMarkdown(const String &in) {
  String out;
  out.reserve(in.length());
  bool prevBlank = true;
  int start = 0;
  while (true) {
    int nl = in.indexOf('\n', start);
    bool last = nl < 0;
    if (last) nl = in.length();
    String line = in.substring(start, nl);
    line.trim();
    // Heading and block-quote markers at the start of a line.
    while (line.length() > 0 && (line[0] == '#' || line[0] == '>')) {
      line = line.substring(1);
      line.trim();
    }
    if (line.startsWith("* ")) line = "- " + line.substring(2);
    line.replace("**", "");
    line.replace("__", "");
    line.replace("`", "");

    String clean;
    for (int i = 0; i < (int)line.length(); i++) {
      char c = line[i];
      if (c == '*') {
        // Keep '*' only as a maths operator ("3 * 4", "2*3"); drop emphasis.
        char p = i > 0 ? line[i - 1] : ' ';
        char q = i + 1 < (int)line.length() ? line[i + 1] : ' ';
        bool digitOrSpaceL = (p >= '0' && p <= '9') || p == ' ';
        bool digitOrSpaceR = (q >= '0' && q <= '9') || q == ' ';
        if (!(digitOrSpaceL && digitOrSpaceR)) continue;
      }
      if (c == ' ' && (clean.length() == 0 || clean[clean.length() - 1] == ' ')) continue;
      clean += c;
    }

    // Collapse runs of blank lines to a single blank line.
    if (clean.length() > 0 || !prevBlank) {
      if (out.length() > 0) out += '\n';
      out += clean;
      prevBlank = clean.length() == 0;
    }
    if (last) break;
    start = nl + 1;
  }
  out.trim();
  return out;
}

static String displayCleanAiText(const String &reply) {
  return displayStripMarkdown(displayAsciiOnly(displayUrlDecodeOnce(reply)));
}

void DisplayManager::showConversationResponse(const String &response) {
  if (!s_tft) return;
  DisplayGuard g;
  setScreen(Screen::CONVERSATION);
  s_conversationThinking = false;
  s_tft->fillScreen(COLOR_BG);
  drawStatusBar(s_rssi, s_sdOnline, s_wifiOnline, s_dashboardOnline);
  // Happy mascot (not listening) — the answer phase, not the capture phase.
  drawMascot(TFT_HEIGHT / 2, 50, COLOR_ACCENT, true, false);
  // New message → wrap fresh and reset the scroll position to the top.
  setupTextView(s_responseView, displayCleanAiText(response), 23, 6);
  repaintResponseText();
}



void DisplayManager::showDownloadProgress(const String &name, int progress) {
  DisplayGuard g;
  setScreen(Screen::DOWNLOAD);
  s_operationName = name;
  s_progress = constrain(progress, 0, 100);
  s_tft->fillScreen(COLOR_BG);
  drawCenteredText("Downloading", 22, 2, COLOR_PRIMARY);
  drawWrappedText(name, 8, 52, 19, 1, COLOR_TEXT, 12);
  drawProgressBar(10, 84, TFT_HEIGHT - 20, 10, s_progress, COLOR_CYAN);
  drawCenteredText(String(s_progress) + "%", 104, 1, COLOR_TEXT);
}

void DisplayManager::updateDownloadProgress(int progress) {
  DisplayGuard g;
  // Self-contained: only paint when the download screen is actually up.
  if (s_currentScreen != Screen::DOWNLOAD) return;

  if (progress < 0) {
    // Total size unknown — no meaningful percentage. Drive the sweeping-bar
    // animation here because the main loop is blocked inside the download.
    s_animationFrame++;
    drawDownloadAnimation();
    return;
  }

  int p = constrain(progress, 0, 100);
  if (p == s_progress) return;
  s_progress = p;
  drawProgressBar(10, 84, TFT_HEIGHT - 20, 10, s_progress, COLOR_CYAN);
  s_tft->fillRect(0, 99, TFT_HEIGHT, 15, COLOR_BG);
  drawCenteredText(String(s_progress) + "%", 104, 1, COLOR_TEXT);
}

void DisplayManager::drawDownloadAnimation() {
  // A sweeping segment across the bar — a busy indicator for downloads whose
  // total size is unknown. Redraws only the bar + status line regions.
  const int barX = 10, barY = 84, barW = TFT_HEIGHT - 20, barH = 10;
  const int segW = 16;
  s_tft->fillRoundRect(barX, barY, barW, barH, 3, COLOR_BAR_BG);
  int pos = (s_animationFrame * 12) % (barW - segW + 2);
  s_tft->fillRoundRect(barX + pos, barY + 1, segW, barH - 2, 2, COLOR_CYAN);

  // Cycling dots on the status line replace the percentage.
  s_tft->fillRect(0, 99, TFT_HEIGHT, 15, COLOR_BG);
  String label = "Downloading";
  for (int i = 0; i < 1 + (s_animationFrame % 3); ++i) label += ".";
  drawCenteredText(label, 104, 1, COLOR_MUTED);
}

void DisplayManager::showUpdateProgress(int progress, const String &version) {
  DisplayGuard g;
  setScreen(Screen::UPDATE);
  s_progress = constrain(progress, 0, 100);
  s_tft->fillScreen(COLOR_BG);
  drawCenteredText("Updating device", 24, 2, COLOR_PRIMARY);
  drawCenteredText(version.length() ? "v" + version : "Please keep powered", 51, 1, COLOR_TEXT);
  drawProgressBar(10, 75, TFT_HEIGHT - 20, 10, s_progress, COLOR_ACCENT);
  drawCenteredText(String(s_progress) + "%", 96, 1, COLOR_TEXT);
  drawCenteredText("Do not unplug", 115, 1, COLOR_MUTED);
}

void DisplayManager::showError(const String &message) {
  showError("Error", message);
}

void DisplayManager::showNoWifi() {
  DisplayGuard g;
  // Distinct, specific screen — "Wi-Fi unavailable" full titles overflowed
  // the size-2 error header and were cut off at the panel edge.
  setScreen(Screen::ERROR_STATE);
  s_errorMessage = "Retrying...";
  s_tft->fillScreen(COLOR_BG);
  s_tft->fillRect(0, 0, TFT_HEIGHT, 22, COLOR_ERROR);
  drawCenteredText("Wi-Fi down", 5, 2, COLOR_TEXT);
  drawCenteredText("Retrying...", 48, 1, COLOR_ACCENT);
  drawCenteredText("Data + sound paused", 70, 1, COLOR_MUTED);
}

void DisplayManager::showDashboardOffline() {
  DisplayGuard g;
  setScreen(Screen::DASHBOARD_OFFLINE);
  s_dashboardOnline = false;
  s_tft->fillScreen(COLOR_BG);
  s_tft->fillRoundRect(8, 8, TFT_HEIGHT - 16, 112, 8, COLOR_BAR_BG);
  s_tft->drawRoundRect(8, 8, TFT_HEIGHT - 16, 112, 8, COLOR_PRIMARY2);

  // Polished illustration: a friendly cloud/dashboard icon (larger, centered)
  // with a clear disconnected badge in the top-right corner.
  const int cx = TFT_HEIGHT / 2;
  s_tft->fillCircle(cx - 14, 42, 12, COLOR_PRIMARY);
  s_tft->fillCircle(cx, 36, 15, COLOR_PRIMARY);
  s_tft->fillCircle(cx + 14, 42, 11, COLOR_PRIMARY);
  s_tft->fillRoundRect(cx - 20, 42, 40, 15, 7, COLOR_PRIMARY);
  // Disconnected badge (red circle + white X) — animateOffline pulses around it.
  s_tft->fillCircle(136, 20, 8, COLOR_ERROR);
  s_tft->drawLine(132, 16, 140, 24, COLOR_TEXT);
  s_tft->drawLine(140, 16, 132, 24, COLOR_TEXT);

  // Clear two-line status heading with a consistent accent for the failure.
  drawCenteredText("Dashboard", 60, 2, COLOR_TEXT);
  drawCenteredText("Offline", 76, 2, COLOR_ACCENT);
  drawCenteredText("Wi-Fi is connected", 95, 1, COLOR_SUCCESS);
  drawCenteredText("Connecting to Dashboard...", 108, 1, COLOR_ACCENT);
}

void DisplayManager::showSdMissing() { showError("SD missing", "Insert card to play media"); }

void DisplayManager::showError(const String &title, const String &message) {
  if (!s_tft) return;
  DisplayGuard g;
  setScreen(Screen::ERROR_STATE);
  s_errorMessage = message;
  s_tft->fillScreen(COLOR_BG);
  s_tft->fillRect(0, 0, TFT_HEIGHT, 22, COLOR_ERROR);
  // Size-2 header holds ~13 chars; longer titles drop to size 1 instead of
  // being clipped mid-word at the panel edge.
  if (title.length() > 13) drawCenteredText(title, 7, 1, COLOR_TEXT);
  else drawCenteredText(title, 5, 2, COLOR_TEXT);
  // Word-wrapped, scrollable message window (was: fixed 4-line window with
  // mid-word breaks). New message → scroll restarts at the top.
  setupTextView(s_errorView, message, 20, 4);
  repaintErrorText();
  drawCenteredText("Retrying...", 100, 1, COLOR_ACCENT);
}

void DisplayManager::drawStatusBar(int rssi, bool sdOk, bool wifiOk, bool dashboardOk) {
  s_tft->fillRect(0, 0, TFT_HEIGHT, 17, COLOR_BAR_BG);
  s_tft->setTextSize(1);
  s_tft->setCursor(4, 4);
  s_tft->setTextColor(wifiOk ? COLOR_SUCCESS : COLOR_ERROR);
  s_tft->print("Wi");
  s_tft->setTextColor(COLOR_MUTED);
  s_tft->setCursor(22, 4);
  s_tft->print(rssi < 0 ? String(rssi) + "dB" : "--");
  s_tft->setCursor(94, 4);
  s_tft->setTextColor(dashboardOk ? COLOR_SUCCESS : COLOR_ERROR);
  s_tft->print("DB");
  s_tft->setCursor(125, 4);
  s_tft->setTextColor(sdOk ? COLOR_SUCCESS : COLOR_ERROR);
  s_tft->print("SD");
}

void DisplayManager::drawCenteredText(const String &text, int y, int size, uint16_t color) {
  s_tft->setTextSize(size);
  s_tft->setTextColor(color);
  int16_t x1, y1;
  uint16_t w, h;
  s_tft->getTextBounds(text, 0, 0, &x1, &y1, &w, &h);
  // Keep the cursor inside the panel: over-wide centered text previously
  // started at a negative x (chars clipped at the panel's left edge).
  int x = 0;
  if ((int)w < TFT_HEIGHT) x = (TFT_HEIGHT - (int)w) / 2;
  s_tft->setCursor(x, y);
  s_tft->print(text);
}

String DisplayManager::ellipsize(const String &text, size_t maxChars) {
  if (text.length() <= maxChars) return text;
  if (maxChars <= 3) return text.substring(0, maxChars);
  return text.substring(0, maxChars - 3) + "...";
}

String DisplayManager::formatPlaybackTime(uint32_t milliseconds) {
  uint32_t seconds = milliseconds / 1000;
  uint32_t minutes = seconds / 60;
  seconds %= 60;
  return String(minutes) + ":" + (seconds < 10 ? "0" : "") + String(seconds);
}

// ─── Word-aware text layout ─────────────────────────────────────────────────
// Shared by SETUP, DOWNLOAD, NOW PLAYING titles and the TextView scrollers.
// Classic GFX font is monospace: 6 px per char per size unit, so "chars" is
// the natural budget. Words longer than the line are hard-split (they would
// otherwise overflow or be clipped).

// Split into words (single spaces; '\n' forces a line break).
static void collectWords(const String &text, std::vector<String> &out) {
  String word;
  for (size_t i = 0; i < text.length(); ++i) {
    char c = text[i];
    if (c == ' ') {
      if (word.length() > 0) { out.push_back(word); word = ""; }
    } else if (c == '\n') {
      if (word.length() > 0) { out.push_back(word); word = ""; }
      out.push_back("\n");  // explicit break marker
    } else {
      word += c;
    }
  }
  if (word.length() > 0) out.push_back(word);
}

static std::vector<String> wrapWordsImpl(const String &text, int maxChars) {
  std::vector<String> lines;
  if (maxChars <= 0 || text.length() == 0) return lines;

  std::vector<String> words;
  collectWords(text, words);

  String line;
  for (const String &wordOrNull : words) {
    const String &word = wordOrNull;
    if (word == "\n") {  // forced break
      lines.push_back(line);
      line = "";
      continue;
    }
    if ((int)word.length() > maxChars) {
      // Long word: flush the current line, then hard-split the word.
      if (line.length() > 0) { lines.push_back(line); line = ""; }
      String rest = word;
      while ((int)rest.length() > maxChars) {
        lines.push_back(rest.substring(0, maxChars));
        rest = rest.substring(maxChars);
      }
      line = rest;  // remainder may still gain following words
      continue;
    }
    if (line.length() == 0) {
      line = word;
    } else if ((int)line.length() + 1 + (int)word.length() <= maxChars) {
      line += " ";
      line += word;
    } else {
      lines.push_back(line);
      line = word;
    }
  }
  lines.push_back(line);
  return lines;
}

void DisplayManager::setupTextView(TextView &v, const String &text, int maxChars,
                                   int visibleLines) {
  v.lines = wrapWordsImpl(text, maxChars);
  v.top = 0;  // a NEW message always starts at the top — never inherit scroll
  v.visibleLines = visibleLines;
}

void DisplayManager::drawTextView(const TextView &v, int x, int y, int lineHeight,
                                  uint16_t color) {
  s_tft->setTextSize(1);
  s_tft->setTextColor(color);
  for (int row = 0; row < v.visibleLines; ++row) {
    int idx = v.top + row;
    s_tft->setCursor(x, y + row * lineHeight);
    if (idx < (int)v.lines.size()) s_tft->print(v.lines[idx]);
  }
}

bool DisplayManager::advanceTextView(TextView &v) {
  int total = (int)v.lines.size();
  if (total <= v.visibleLines) return false;  // static — never scrolls
  v.top += 1;
  if (v.top > total - v.visibleLines) v.top = 0;  // restart pass from the top
  return true;
}

void DisplayManager::repaintResponseText() {
  // Text window below the mascot: y 78..127, 6 lines at 8 px, 23 chars wide.
  s_tft->fillRect(4, 78, TFT_HEIGHT - 8, 50, COLOR_BG);
  drawTextView(s_responseView, 6, 80, 8, COLOR_TEXT);
}

void DisplayManager::repaintErrorText() {
  // Message window between the header and the "Retrying..." hint.
  s_tft->fillRect(4, 44, TFT_HEIGHT - 8, 52, COLOR_BG);
  drawTextView(s_errorView, 10, 48, 12, COLOR_TEXT);
}

void DisplayManager::printClippedH(const String &text, int startX, int y, int size,
                                   int winX, int winW, uint16_t color) {
  const int advance = 6 * size;
  s_tft->setTextSize(size);
  s_tft->setTextColor(color);
  int winEnd = winX + winW;
  for (size_t i = 0; i < text.length(); ++i) {
    int gx = startX + (int)i * advance;
    if (gx + advance <= winX) continue;   // fully left of the window
    if (gx >= winEnd) break;              // past the right edge
    if (gx < winX || gx + advance > winEnd) continue;  // partial glyph: skip
    s_tft->setCursor(gx, y);
    s_tft->print(text[i]);
  }
}

void DisplayManager::drawWrappedText(const String &text, int x, int y, int maxChars,
                                      int size, uint16_t color, int lineHeight) {
  // Word-boundary wrapping (was: hard break at maxChars — split words).
  // Everything further than the last fully-fitting line is dropped, same as
  // before, but whole words are kept and long words are hard-split safely.
  std::vector<String> lines = wrapWordsImpl(text, maxChars);
  if (lines.size() == 0) lines.push_back("");
  s_tft->setTextSize(size);
  s_tft->setTextColor(color);
  int cursorY = y;
  for (const String &line : lines) {
    if (cursorY + lineHeight > TFT_WIDTH) break;  // beyond the bottom edge
    s_tft->setCursor(x, cursorY);
    s_tft->print(line);
    cursorY += lineHeight;
  }
}

void DisplayManager::drawMascot(int cx, int cy, uint16_t faceColor, bool happy, bool listening) {
  if (listening) {
    // Rounded ears plus speakers make the listening intent explicit. The
    // speaker rings are the mascot's accent color (yellow) so they stay
    // consistent with the character no matter which screen shows it.
    s_tft->fillRoundRect(cx - 37, cy - 13, 10, 27, 5, COLOR_PRIMARY2);
    s_tft->fillRoundRect(cx + 27, cy - 13, 10, 27, 5, COLOR_PRIMARY2);
  }
  s_tft->fillCircle(cx, cy, 27, faceColor);
  if (listening) {
    // Headphone headband (ListeningEmoji reference): a 2-px accent arc
    // hugging the head top, passing just above the two ear cups. Upper-half
    // quarters only (0x1 upper-left, 0x2 upper-right); radii 28/29 keep the
    // band 1–2 px clear of the face outline and below the status bar row.
    // Drawn once with the face on the recording screen (the listening screen
    // uses the listening emoji, which has no ears or headband).
    s_tft->drawCircleHelper(cx, cy, 29, 0x1 | 0x2, COLOR_ACCENT);
    s_tft->drawCircleHelper(cx, cy, 28, 0x1 | 0x2, COLOR_ACCENT);
    // drawCircleHelper skips the exact top-center pixel (its loop starts at
    // x=1) — close the 1-px notch on both band radii explicitly.
    s_tft->drawPixel(cx, cy - 29, COLOR_ACCENT);
    s_tft->drawPixel(cx, cy - 28, COLOR_ACCENT);
  }
  if (listening) {
    // Wide open laughing smile (matches the ListeningEmoji reference):
    // a black disc with its upper half cut back to the face color gives
    // the classic open-smile crescent. Drawn BEFORE the eyes so any
    // overlap is hidden under the eye circles.
    s_tft->fillCircle(cx, cy + 4, 9, COLOR_BG);
    s_tft->fillCircle(cx, cy - 3, 9, faceColor);
  }
  // Big glossy eyes (true emoji proportions) with a tiny white shine dot
  // in the upper-right of each pupil — the reference sticker's sparkly look.
  s_tft->fillCircle(cx - 9, cy - 7, 5, COLOR_BG);
  s_tft->fillCircle(cx + 9, cy - 7, 5, COLOR_BG);
  s_tft->fillCircle(cx - 7, cy - 9, 1, COLOR_TEXT);
  s_tft->fillCircle(cx + 11, cy - 9, 1, COLOR_TEXT);
  if (listening) {
    s_tft->drawCircle(cx - 37, cy, 7, COLOR_ACCENT);
    s_tft->drawCircle(cx + 37, cy, 7, COLOR_ACCENT);
  } else if (happy) {
    for (int angle = 20; angle <= 160; angle += 5) {
      float rad = angle * PI / 180.0f;
      s_tft->fillCircle(cx + (int)(cos(rad) * 13), cy + 3 + (int)(sin(rad) * 13), 2, COLOR_BG);
    }
  } else {
    s_tft->drawLine(cx - 8, cy + 10, cx + 8, cy + 10, COLOR_BG);
  }
}

void DisplayManager::drawPlaybackAnimation() {
  s_tft->fillRect(118, 25, 37, 43, COLOR_BG);
  for (int i = 0; i < 4; ++i) {
    int height = 7 + ((s_animationFrame + i * 2) % 6) * 4;
    s_tft->fillRoundRect(120 + i * 8, 62 - height, 5, height, 2, COLOR_ACCENT);
  }
}

void DisplayManager::drawPlaybackProgress() {
  int progress = AudioManager::getPlaybackProgress();
  uint32_t positionMs = AudioManager::getPlaybackPositionMs();
  uint32_t durationMs = AudioManager::getPlaybackDurationMs();
  if (progress != s_progress) {
    s_progress = progress;
    drawProgressBar(7, 103, TFT_HEIGHT - 14, 7, s_progress, COLOR_ACCENT);
  }
  // Time row: repaint only when the rendered string differs (the old code
  // cleared + redrew the same "m:ss / m:ss" text every 250 ms — a steady
  // low-level flicker source while playing).
  String timeText = formatPlaybackTime(positionMs) + " / " +
                    (durationMs > 0 ? formatPlaybackTime(durationMs) : "--:--");
  if (timeText != s_lastPlayTime) {
    s_lastPlayTime = timeText;
    s_tft->fillRect(7, 114, TFT_HEIGHT - 14, 12, COLOR_BG);
    s_tft->setCursor(7, 116);
    s_tft->setTextSize(1);
    s_tft->setTextColor(COLOR_MUTED);
    s_tft->print(timeText);
  }
}

void DisplayManager::drawOfflineAnimation() {
  // A subtle pulse ring around the disconnected badge — a gentle
  // "reconnecting" heartbeat without any jarring full-screen redraws.
  s_tft->drawCircle(136, 20, 10, COLOR_BAR_BG);
  s_tft->drawCircle(136, 20, 11, COLOR_BAR_BG);
  int ring = 10 + (s_animationFrame % 2);
  s_tft->drawCircle(136, 20, ring, COLOR_ERROR);

  // Animated status line: alternate between "Connecting to Dashboard" and
  // "Reconnecting" while cycling 1→3 dots, giving a soft loading feel.
  s_tft->fillRect(0, 107, TFT_HEIGHT, 10, COLOR_BAR_BG);
  String base = ((s_animationFrame / 4) % 2 == 0)
    ? "Connecting to Dashboard" : "Reconnecting";
  int dots = 1 + (s_animationFrame % 3);
  for (int i = 0; i < dots; ++i) base += ".";
  drawCenteredText(base, 108, 1, COLOR_ACCENT);
}

void DisplayManager::drawProgressBar(int x, int y, int width, int height, int progress,
                                     uint16_t fillColor) {
  progress = constrain(progress, 0, 100);
  s_tft->fillRoundRect(x, y, width, height, 3, COLOR_BAR_BG);
  int fillWidth = (width - 2) * progress / 100;
  if (fillWidth > 0) s_tft->fillRoundRect(x + 1, y + 1, fillWidth, height - 2, 2, fillColor);
}

// ─── IDLE screen: full paint + partial dynamic refreshes ────────────────────

String DisplayManager::idleBottomText() {
  // Single source of truth for the bottom status line, shared by the full
  // paint and the partial refresh so the two can never drift apart.
  return s_dashboardOnline ? "Online | Ready to play" : "Dashboard offline";
}

void DisplayManager::refreshIdleText(bool forceAll) {
  if (!s_tft || s_currentScreen != Screen::IDLE) return;
  // Don't fight an active toast: it clears to a clean region and the lower
  // rows are re-refreshed right after (see clearToast).
  bool toastActive = s_toastMessage.length() > 0;

  // Status bar (rssi/network flags) — signature includes everything it renders.
  String statusKey = String(s_rssi) + String(s_sdOnline ? 1 : 0) +
                     String(s_wifiOnline ? 1 : 0) + String(s_dashboardOnline ? 1 : 0);
  if (!toastActive && (forceAll || statusKey != s_lastIdleStatusKey)) {
    drawStatusBar(s_rssi, s_sdOnline, s_wifiOnline, s_dashboardOnline);
    s_lastIdleStatusKey = statusKey;
  }

  // Clock (size 2, rows ~82..98) — strongest visual change; skip identical.
  if (!toastActive && (forceAll || s_idleTime != s_lastIdleClock)) {
    s_tft->fillRect(0, 79, TFT_HEIGHT, 21, COLOR_BG);
    drawCenteredText(s_idleTime, 82, 2, COLOR_TEXT);
    s_lastIdleClock = s_idleTime;
  }

  // Device name + bottom line (rows 102..127). The toast overlay sits here.
  if (toastActive) return;
  String dev = ellipsize(s_deviceName.length() ? s_deviceName : "HeyNonu", 24);
  if (forceAll || dev != s_lastIdleDevice) {
    s_tft->fillRect(0, 102, TFT_HEIGHT, 11, COLOR_BG);
    drawCenteredText(dev, 105, 1, COLOR_MUTED);
    s_lastIdleDevice = dev;
  }
  String bottom = idleBottomText();
  if (forceAll || bottom != s_lastIdleBottom) {
    s_tft->fillRect(0, 113, TFT_HEIGHT, 15, COLOR_BG);
    drawCenteredText(bottom, 117, 1, s_dashboardOnline ? COLOR_SUCCESS : COLOR_ACCENT);
    s_lastIdleBottom = bottom;
  }
}

void DisplayManager::redrawIdle() {
  s_tft->fillScreen(COLOR_BG);
  drawStatusBar(s_rssi, s_sdOnline, s_wifiOnline, s_dashboardOnline);
  drawMascot(TFT_HEIGHT / 2, 49, COLOR_ACCENT, true, false);
  drawCenteredText(s_idleTime, 82, 2, COLOR_TEXT);
  drawCenteredText(ellipsize(s_deviceName.length() ? s_deviceName : "HeyNonu", 24), 105, 1, COLOR_MUTED);
  drawCenteredText(idleBottomText(), 117, 1,
                   s_dashboardOnline ? COLOR_SUCCESS : COLOR_ACCENT);
  // Record what was painted so the partial path can diff against it.
  s_lastIdleClock = s_idleTime;
  s_lastIdleDevice = ellipsize(s_deviceName.length() ? s_deviceName : "HeyNonu", 24);
  s_lastIdleBottom = idleBottomText();
  s_lastIdleStatusKey = String(s_rssi) + String(s_sdOnline ? 1 : 0) +
                        String(s_wifiOnline ? 1 : 0) + String(s_dashboardOnline ? 1 : 0);
}

// ─── Toast overlay ───────────────────────────────────────────────────────────

void DisplayManager::drawToast() {
  if (s_toastMessage.length() == 0 || !s_tft) return;
  int toastY = TFT_WIDTH - 20;
  s_tft->fillRect(0, toastY, TFT_HEIGHT, 20, COLOR_PRIMARY);
  s_tft->setTextSize(1);
  s_tft->setTextColor(COLOR_TEXT);
  s_tft->setCursor(5, toastY + 6);
  s_tft->print(ellipsize(s_toastMessage, 25));
}

void DisplayManager::clearToast() {
  s_toastMessage = "";
  if (s_tft) s_tft->fillRect(0, TFT_WIDTH - 20, TFT_HEIGHT, 20, COLOR_BG);
  // The toast cleared a hole in the screen bottom: restore exactly the rows
  // it covered instead of waiting for the next unrelated repaint.
  if (s_currentScreen == Screen::NOW_PLAYING) {
    s_lastPlayTime = "";       // force the time row to repaint
    drawPlaybackProgress();
  } else if (s_currentScreen == Screen::IDLE) {
    // forceAll: the toast erased rows the diff-caches still believe are
    // painted — without the force they would be skipped and stay blank.
    refreshIdleText(true);
  } else if (s_currentScreen == Screen::ERROR_STATE) {
    repaintErrorText();
  } else if (s_currentScreen == Screen::LISTENING) {
    drawCenteredText("Speak now or press BOOT", 119, 1, COLOR_MUTED);
  } else if (s_currentScreen == Screen::AI_RECORDING) {
    // Rows 108..127 hold the hint (partially) and the duration line. The
    // hint is constant; the duration repaints on its next update tick.
    s_tft->fillRect(0, 105, TFT_HEIGHT, 10, COLOR_BG);
    drawCenteredText("Release BOOT to stop", 105, 1, COLOR_MUTED);
  }
}
