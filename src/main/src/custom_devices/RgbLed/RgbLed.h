/**
 * RgbLed.h — example custom hardware module (WS2812B addressable RGB LED).
 *
 * This file is the TEMPLATE for any device a user adds. It shows the full
 * contract from custom_devices/README.md:
 *
 *   1. HW constants at the top (pin + LED count — edit for your wiring).
 *   2. A small class with plain hardware functions (init + actions).
 *   3. registerTools() (declared here, defined in the .cpp) that builds the
 *      MCP tools with McpServer::addTool().
 *   4. An <NAME>_REGISTER() macro so CustomDevices.h can activate it with
 *      ONE line.
 *
 * The default pin (14) is the onboard WS2812B status LED of the AI Explorer
 * S3 (BOARD_LED in src/config/pins.h). Change RGB_LED_PIN to your own free
 * GPIO if you wired an external strip instead.
 */
#pragma once

#include <Arduino.h>

// ─── Hardware configuration (EDIT THESE for your wiring) ────────────────────
#define RGB_LED_PIN    14   // GPIO14 = onboard WS2812B. External strip: any
                            // free GPIO (see src/config/pins.h — avoid the
                            // taken ones listed in custom_devices/README.md §7)
#define RGB_LED_COUNT  1    // number of addressable LEDs in the chain

// Registration macro consumed by custom_devices/CustomDevices.h.
#define RGB_LED_REGISTER() registerRgbLedTools()

class RgbLedDevice {
public:
  /** Configure the pin and put the LED to a known state (off). Idempotent. */
  static void init();

  /** Drive the whole strip to one color with a 0-100% brightness scale. */
  static void apply(uint8_t r, uint8_t g, uint8_t b, uint8_t brightnessPercent);

  /** Remembered color, exposed so voice commands like "brighter" can reuse it. */
  static uint8_t lastR() { return s_r; }
  static uint8_t lastG() { return s_g; }
  static uint8_t lastB() { return s_b; }
  static uint8_t lastBrightness() { return s_brightness; }

  /**
   * Build the MCP tools for this device. Called ONCE at boot from
   * CustomDevices.h (via the RGB_LED_REGISTER macro). Does NOT block: the
   * whole thing is a handful of register entries.
   */
  static void registerTools();

private:
  static uint8_t s_r, s_g, s_b, s_brightness;
  static bool s_initialized;
};

/** Free function variant so the macro can be used at namespace scope. */
void registerRgbLedTools();
