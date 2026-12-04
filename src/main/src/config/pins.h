/**
 * pins.h — Authoritative pin map for the OceanLabz AI Explorer S3 (ESP32-S3).
 *
 * Source: tools/pin_configuration/pins_ai_explorer_s3.h from the OceanLabz
 * board package. Copied verbatim per docs/HARDWARE.md §2.
 *
 * NEVER change these without updating the hardware documentation.
 */
#pragma once

// ─── Power / System ──────────────────────────────────────────────────────────
static const int BOARD_LED = 14;  // WS2812B RGB status LED

// ─── Microphone — INMP441 (I²S RX, port 0) ───────────────────────────────────
static const int MIC_WS       = 39;  // WS (LRCLK)
static const int MIC_SCK      = 40;  // SCK (BCLK)
static const int MIC_SD       = 41;  // SD (DOUT)
static const int I2S_MIC_PORT = 0;   // I²S peripheral 0

// ─── Speaker Amplifier — MAX98357A (I²S TX, port 1) ──────────────────────────
static const int SPEAKER_LRCK     = 21;  // LRCK (WS)
static const int SPEAKER_BCLK     = 48;  // BCLK
static const int SPEAKER_DIN      = 47;  // DIN
static const int I2S_SPEAKER_PORT = 1;   // I²S peripheral 1

// ─── SD_MMC Card (1-bit mode) ────────────────────────────────────────────────
static const int SD_CMD = 3;
static const int SD_CLK = 2;
static const int SD_D0  = 46;

// ─── SPI TFT Display (ST7735, 1.8") ──────────────────────────────────────────
static const int TFT_BL   = 42;  // Backlight (HIGH = on)
static const int TFT_MOSI = 44;  // SPI MOSI
static const int TFT_CLK  = 43;  // SPI SCK
static const int TFT_DC   = 38;  // Data/Command
static const int TFT_RST  = 1;   // Reset
static const int TFT_CS   = 45;  // Chip select
static const int TFT_MISO = -1;  // Not connected

// static const int TFT_BL   = 44;  // Backlight (HIGH = on)
// static const int TFT_MOSI = 42;  // SPI MOSI
// static const int TFT_CLK  = 38;  // SPI SCK
// static const int TFT_DC   = 1;  // Data/Command
// static const int TFT_RST  = 43;   // Reset
// static const int TFT_CS   = 45;  // Chip select
// static const int TFT_MISO = -1;  // Not connected

// ─── Display geometry ────────────────────────────────────────────────────────
static const int TFT_WIDTH  = 128;
static const int TFT_HEIGHT = 160;

// ─── Audio parameters ────────────────────────────────────────────────────────
static const int MIC_SAMPLE_RATE     = 16000;  // Hz
static const int MIC_BITS_PER_SAMPLE = 32;     // 32-bit read (24-bit data)
static const int MIC_DMA_BUFFERS     = 4;
static const int MIC_DMA_BUF_LEN     = 64;

static const int SPK_DMA_BUFFERS     = 8;
static const int SPK_DMA_BUF_LEN     = 256;
