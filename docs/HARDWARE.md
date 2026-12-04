# Hardware — HeyNonu Firmware by OceanLabz

> Board: **OceanLabz AI Explorer S3** (ESP32‑S3). This document defines the pin map, peripherals, wiring notes, and which existing example code is reused.

---

## 1. Hardware Bill of Materials

| Component | Part | Interface | Notes |
|-----------|------|-----------|-------|
| MCU | ESP32‑S3 | — | Dual‑core, Wi‑Fi + BLE, PSRAM recommended |
| Microphone | INMP441 | I²S (RX) | 24‑bit digital MEMS mic |
| Speaker Amp | MAX98357A | I²S (TX) | 3W Class‑D, drives 4–8Ω speaker |
| Display | 1.8" SPI TFT (ST7735) | SPI | 128×160, 16‑bit colour |
| Storage | microSD card | SD_MMC 1‑bit | FAT32 recommended |
| LED | WS2812B (onboard) | GPIO (timing‑critical) | Status indicator |
| Speaker | 4–8Ω, ≤3W | — | External, wired to SPK+/SPK‑ |
| (Optional) Camera | OV2640/OV3660/OV5640 | Parallel | Available on board; **out of scope for v1** |

---

## 2. Pin Map (authoritative)

Source: `tools/pin_configuration/pins_ai_explorer_s3.h` from the OceanLabz board package. These are copied verbatim into [`src/main/src/config/pins.h`](../src/main/src/config/pins.h) and credited.

### 2.1 Power / System
| Signal | GPIO | Notes |
|--------|------|-------|
| `BOARD_LED` | 14 | RGB LED (NeoPixel / WS2812B) — status |

### 2.2 Microphone — INMP441 (I²S RX, port 0)
| Signal | GPIO | INMP441 pin |
|--------|------|-------------|
| `MIC_WS` | 39 | WS (LRCLK) |
| `MIC_SCK` | 40 | SCK (BCLK) |
| `MIC_SD` | 41 | SD (DOUT) |
| `I2S_MIC_PORT` | 0 | I²S peripheral 0 |

> INMP441 wiring: VDD → 3.3V (**not 5V**), GND → GND, L/R → GND (left channel).

### 2.3 Speaker Amplifier — MAX98357A (I²S TX, port 1)
| Signal | GPIO | MAX98357A pin |
|--------|------|---------------|
| `SPEAKER_LRCK` | 21 | LRCK (WS) |
| `SPEAKER_BCLK` | 48 | BCLK |
| `SPEAKER_DIN` | 47 | DIN |
| `I2S_SPEAKER_PORT` | 1 | I²S peripheral 1 |

### 2.4 SD_MMC Card (1‑bit mode)
| Signal | GPIO |
|--------|------|
| `SD_CMD` | 3 |
| `SD_CLK` | 2 |
| `SD_D0` | 46 |

> Mount with `SD_MMC.setPins(SD_CLK, SD_CMD, SD_D0)` then `SD_MMC.begin("/sdcard", true)` (1‑bit mode).

### 2.5 SPI TFT Display (ST7735, 1.8")
| Signal | GPIO | Notes |
|--------|------|-------|
| `TFT_BL` | 42 | Backlight (HIGH = on) |
| `TFT_MOSI` | 44 | SPI MOSI |
| `TFT_CLK` | 43 | SPI SCK |
| `TFT_DC` | 38 | Data/Command |
| `TFT_RST` | 1 | Reset (GPIO1/U0TXD works) |
| `TFT_CS` | 45 | Chip select |
| `TFT_MISO` | -1 | Not connected |

> Use `SPIClass tftSPI(FSPI)`; `tftSPI.begin(TFT_CLK, -1, TFT_MOSI, TFT_CS)`; `tft.initR(INITR_BLACKTAB)`; rotation `1` (landscape) recommended.

### 2.6 I²C OLED (alternative display — NOT used together with TFT)
| Signal | GPIO | Note |
|--------|------|------|
| `OLED_SDA` | 43 | Shared with `TFT_CLK` |
| `OLED_SCL` | 44 | Shared with `TFT_MOSI` |

> Do **not** connect OLED and TFT simultaneously (shared pins). This project uses the **TFT** only.

### 2.7 Camera (parallel) — out of scope for v1
Pins are fixed by board layout (XCLK=15, PCLK=13, VSYNC=6, HREF=7, SIOD=4, SIOC=5, D0–D7 = 11,9,8,10,12,18,17,16). Not used in v1.

---

## 3. I²S Bus Configuration

| Bus | Port | Direction | Device |
|-----|------|-----------|--------|
| Mic | `I2S_NUM_0` | RX | INMP441 |
| Speaker | `I2S_NUM_1` | TX | MAX98357A |

Two separate I²S peripherals are used so mic and speaker can run independently (important for half‑duplex voice: record → stop → play).

### Recommended audio parameters
| Parameter | Mic (capture) | Speaker (playback) |
|-----------|---------------|--------------------|
| Sample rate | 16000 Hz | source‑dependent (8–48k) |
| Bits | 32‑bit read (24‑bit data) → 16‑bit PCM | 16‑bit |
| Channels | Mono (left) | Mono |
| DMA buffers | 4 × 64 (low latency) | 8 × 256 (smooth playback) |

---

## 4. Wiring Summary

```
ESP32-S3 (AI Explorer S3)
├── INMP441  : WS=39, SCK=40, SD=41   (I2S port 0, RX)
├── MAX98357A: LRCK=21, BCLK=48, DIN=47 (I2S port 1, TX) → Speaker
├── TFT 1.8" : CS=45, DC=38, RST=1, MOSI=44, CLK=43, BL=42 (FSPI)
├── microSD  : CMD=3, CLK=2, D0=46 (SD_MMC 1-bit)
└── WS2812B  : GPIO14 (status LED)
```

---

## 5. Reuse Map (existing examples → firmware modules)

| Existing example | What it proves | Reused in firmware module |
|------------------|----------------|---------------------------|
| `tools/pin_configuration/pins_ai_explorer_s3.h` | Authoritative pin map | `config/pins.h` (verbatim) |
| `examples/02-display/02_tft_graphics/02_tft_graphics.ino` | ST7735 init, GFX primitives, centred text | `DisplayManager` driver init + UI helpers |
| `examples/04-storage/01_sdmmc_card_test/01_sdmmc_card_test.ino` | SD_MMC 1‑bit mount, card info, file R/W | `SDManager` mount + info + file ops |
| `examples/06-advanced/01_mp3_player/01_mp3_player.ino` (+ `minimp3.h`) | MP3/WAV decode → I²S, playlist scan, FreeRTOS task, static scratch buffer | `AudioManager` decode + I²S + playlist |
| `examples/03-audio/01_mic_recorder/01_mic_recorder.ino` | INMP441 I²S RX, 32→16‑bit scaling, DC removal | `SpeechManager` capture layer |
| External ESP32 voice-assistant reference (`chat_local_whisper_tts.ino`, class `LocalWhisperASRChat`) | VAD, WAV header build, silence detect, STT HTTP upload, TTS download+play | `SpeechManager` VAD + STT/TTS orchestration |
| External ESP32 voice-assistant reference (`ArduinoGPTChat`) | LLM HTTP integration, conversation memory | `WebApiClient` LLM helper (cloud path) |
| External ESP32 voice-assistant reference (`server.py`) | Flask `/asr` (faster‑whisper) + `/tts` (pyttsx3) | `ai-bridge/server.py` (outside this repository) |

### Key proven facts to preserve
- **minimp3 scratch buffer must be `static`** (off‑stack) so the playback task can use an 8 KB stack. The vendored `minimp3.h` is already patched this way.
- **Wi‑Fi TX power reduced** (`WIFI_POWER_2dBm`) during audio upload reduces brownout resets — keep this for network‑heavy audio operations.
- **INMP441 is 24‑bit**; read 32‑bit frames, shift `>>8` to get 16‑bit PCM, subtract DC offset.
- **TFT and OLED share pins** — use TFT only.

---

## 6. Power Considerations
- INMP441 is **3.3V only** — never 5V.
- Speaker amp can draw peaks; ensure adequate 5V supply to the board. Reduced Wi‑Fi TX power during audio upload mitigates brownouts (proven in the reference voice-assistant example).
- Backlight (`TFT_BL=42`) is active‑HIGH; drive via `DisplayManager` for brightness control (PWM via `ledc`).

---

## 7. Related Documents
- [`FIRMWARE_DESIGN.md`](FIRMWARE_DESIGN.md) — how these pins are used by managers
- [`../README.md`](../README.md) — build, configuration and provisioning
- [`../THIRD_PARTY_NOTICES.md`](../THIRD_PARTY_NOTICES.md) — third-party and adapted components
