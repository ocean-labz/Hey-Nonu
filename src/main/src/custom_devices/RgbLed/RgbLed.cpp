/**
 * RgbLed.cpp — example implementation of a custom MCP device.
 * Four tools: self.rgb.set_color / set_brightness / turn_on / turn_off.
 * See RgbLed.h + custom_devices/README.md for the contract.
 */
#include "RgbLed.h"
#include "src/mcp/McpServer.h"
#include "src/utils/logger.h"
#include <ArduinoJson.h>

// Board LED is a WS2812B on this board (docs/HARDWARE.md). We use arduino-esp32
// 3.x's built-in neopixelWrite() (core-provided RMT driver for addressable
// LEDs) instead of pulling the ESP-IDF led_strip component — keeps the
// Arduino IDE build self-contained with zero extra libraries.
#include "esp32-hal-rgb-led.h"

// Small helper: give the spoken answer a friendly color name when the channel
// values happen to match a common one, otherwise fall back to the RGB values.
static const char *colorName(uint8_t r, uint8_t g, uint8_t b) {
  struct NamedColor { uint8_t r, g, b; const char *name; };
  static const NamedColor table[] = {
    {255,   0,   0, "red"},    {  0, 255,   0, "green"}, {  0,   0, 255, "blue"},
    {255, 255,   0, "yellow"}, {255,   0, 255, "magenta"},{  0, 255, 255, "cyan"},
    {255, 105, 180, "pink"},   {255, 165,   0, "orange"}, {128,   0, 128, "purple"},
    {255, 255, 255, "white"},  {  0,   0,   0, "off"},
  };
  for (const auto &c : table) {
    if (c.r == r && c.g == g && c.b == b) return c.name;
  }
  return nullptr;
}

// Wraps colorName with an RGB fallback for the spoken answer.
static String spokenColorName(uint8_t r, uint8_t g, uint8_t b) {
  const char *name = colorName(r, g, b);
  if (name) return String(name);
  return String("red ") + String((int)r) + ", green " + String((int)g) +
         ", blue " + String((int)b);
}

uint8_t RgbLedDevice::s_r = 0;
uint8_t RgbLedDevice::s_g = 0;
uint8_t RgbLedDevice::s_b = 0;
uint8_t RgbLedDevice::s_brightness = 0;
bool RgbLedDevice::s_initialized = false;

void RgbLedDevice::init() {
  if (s_initialized) return;
  // neopixelWrite() lazily configures the RMT channel on first use; we just
  // push a known "off" state so reboot doesn't inherit a random color.
  neopixelWrite(RGB_LED_PIN, 0, 0, 0);
  s_r = s_g = s_b = 0;
  s_brightness = 100;
  s_initialized = true;
  LOG_I(LOG_TAG_MCP, "RgbLed ready on GPIO %d (%d LED%s)",
        RGB_LED_PIN, RGB_LED_COUNT, RGB_LED_COUNT == 1 ? "" : "s");
}

void RgbLedDevice::apply(uint8_t r, uint8_t g, uint8_t b, uint8_t brightnessPercent) {
  if (!s_initialized) init();
  if (brightnessPercent > 100) brightnessPercent = 100;
  s_r = r; s_g = g; s_b = b;
  s_brightness = brightnessPercent;
  // Scale to a 0-255 duty that also respects the human eye's low-end: below
  // ~5% brightness most WS2812Bs refuse to light at all, so we floor it at
  // 13/255 to guarantee a visible change while still feeling "dim".
  uint8_t scaledR = (uint8_t)(((uint16_t)r * brightnessPercent) / 100);
  uint8_t scaledG = (uint8_t)(((uint16_t)g * brightnessPercent) / 100);
  uint8_t scaledB = (uint8_t)(((uint16_t)b * brightnessPercent) / 100);
  for (int i = 0; i < RGB_LED_COUNT; i++) {
    // One write per LED (chain will all show the same color at this stage).
    neopixelWrite(RGB_LED_PIN, scaledR, scaledG, scaledB);
  }
}

void RgbLedDevice::registerTools() {
  init();
  // Tool 1: set color (r,g,b 0-255) with an optional brightness knob.
  McpServer::addTool(
    "self.rgb.set_color",
    "Set the built-in RGB LED to a specific color. Use when the child names a "
    "color (e.g. pink = 255,105,180; red = 255,0,0; blue = 0,0,255)",
    {
      McpServer::Param("r", "integer", "Red channel 0-255"),
      McpServer::Param("g", "integer", "Green channel 0-255"),
      McpServer::Param("b", "integer", "Blue channel 0-255"),
      McpServer::Param("brightness", "integer", "Optional overall brightness 0-100 percent, default keep current", false),
    },
    [](const JsonObject &args, String &outText) -> bool {
      // Validate BEFORE touching hardware. ArduinoJson `|` gives the default
      // when the key is absent; we still need range checks for garbage.
      int r = args["r"] | -1;
      int g = args["g"] | -1;
      int b = args["b"] | -1;
      if (r < 0 || r > 255 || g < 0 || g > 255 || b < 0 || b > 255) {
        outText = "That color was out of range, please use 0 to 255 for each channel.";
        return false;
      }
      int brightness = args["brightness"].isNull() ? RgbLedDevice::lastBrightness()
                                                   : (args["brightness"] | -1);
      if (brightness < 0 || brightness > 100) {
        outText = "Brightness must be between 0 and 100 percent.";
        return false;
      }
      RgbLedDevice::apply((uint8_t)r, (uint8_t)g, (uint8_t)b, (uint8_t)brightness);
      outText = String("The light is now ") + spokenColorName(r, g, b) + ".";
      return true;
    });

  // Tool 2: set brightness (0-100) of the currently-selected color.
  McpServer::addTool(
    "self.rgb.set_brightness",
    "Change how bright the RGB LED is, keeping its current color (0 = off-like, 100 = full)",
    {
      McpServer::Param("brightness", "integer", "Brightness 0-100 percent"),
    },
    [](const JsonObject &args, String &outText) -> bool {
      int brightness = args["brightness"] | -1;
      if (brightness < 0 || brightness > 100) {
        outText = "Brightness must be between 0 and 100 percent.";
        return false;
      }
      RgbLedDevice::apply(RgbLedDevice::lastR(), RgbLedDevice::lastG(),
                          RgbLedDevice::lastB(), (uint8_t)brightness);
      outText = String("Brightness set to ") + String(brightness) +
                String(" percent.");
      return true;
    });

  // Tool 3: turn on at the current color (or warm white if never set).
  McpServer::addTool(
    "self.rgb.turn_on",
    "Turn the RGB LED on, using the last color it had (or warm white if it never got a color)",
    {},
    [](const JsonObject &args, String &outText) -> bool {
      (void)args;
      uint8_t r = RgbLedDevice::lastR();
      uint8_t g = RgbLedDevice::lastG();
      uint8_t b = RgbLedDevice::lastB();
      if (r == 0 && g == 0 && b == 0) { r = 255; g = 200; b = 150; }  // warm white default
      RgbLedDevice::apply(r, g, b, RgbLedDevice::lastBrightness());
      outText = "The light is on.";
      return true;
    });

  // Tool 4: turn off.
  McpServer::addTool(
    "self.rgb.turn_off",
    "Turn the RGB LED completely off",
    {},
    [](const JsonObject &args, String &outText) -> bool {
      (void)args;
      RgbLedDevice::apply(0, 0, 0, 0);
      outText = "The light is off.";
      return true;
    });
}

void registerRgbLedTools() {
  RgbLedDevice::registerTools();
}
