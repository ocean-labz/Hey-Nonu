# Third-Party Notices — HeyNonu Firmware by OceanLabz

This file records the origin, licensing status and required notices for material
in this repository that was not written by OceanLabz.

It is the authoritative scope boundary for [`LICENSE`](LICENSE): the MIT grant in
that file covers only material OceanLabz owns or is authorised to license, and it
does **not** extend to anything described in this document.

---

## 1. Vendored source

### minimp3

- **File:** `src/main/src/managers/minimp3.h`
- **Upstream:** https://github.com/lieff/minimp3
- **Author:** lieff
- **License:** CC0 1.0 Universal (public-domain dedication)
- **Redistribution / modification / commercial use:** permitted
- **Obligations:** none; the CC0 dedication statement is preserved verbatim in
  the file header and must not be removed.

The vendored copy carries a local patch (the decoder scratch buffer is `static`
so the playback task can run with an 8 KB stack). That patch is an OceanLabz
modification of CC0 material and is therefore also free of restrictions.

---

## 2. Build-time dependencies (not vendored)

These are installed with the Arduino IDE **Library Manager**. They are **not**
included in this repository and remain under their own licenses; nothing here
grants rights to them.

| Component | Version pin | License | Notes |
|-----------|-------------|---------|-------|
| Arduino core for ESP32 (`esp32 by Espressif Systems`) | 2.0.x | LGPL-2.1 (core) with Apache-2.0 ESP-IDF components | Linked, not vendored |
| Adafruit ST7735 and ST7789 Library | ≥ 1.11.0 | BSD | — |
| Adafruit GFX Library | ≥ 1.11.9 | BSD | — |
| ArduinoJson | 7.x | MIT | — |
| PubSubClient | 2.8 | MIT | — |
| TJpg_Decoder | 1.1.0 | MIT | — |

Copyright in each of the above belongs to its respective authors. Their license
texts ship with the packages when the Library Manager installs them; they are not
reproduced here.

---

## 3. Adapted implementation

The firmware's voice path was written with reference to an external ESP32
voice-assistant project. The files below contain material derived from, or
written alongside, that reference. They are part of this project and are covered
by the MIT grant in [`LICENSE`](LICENSE) together with the rest of the code.

| File | Adapted area |
|------|--------------|
| `src/main/src/managers/SpeechManager.h` | BOOT-button push-to-talk state machine |
| `src/main/src/managers/SpeechManager.cpp` | VAD thresholds, WAV header construction, STT upload / TTS download orchestration |
| `src/main/src/managers/WebApiClient.cpp` | LLM request helper (cloud path) |

The upstream project published no license file and no copyright notice, so no
upstream notice is reproduced here. OceanLabz did not author these files from
scratch and makes no such claim; they must not be described as original OceanLabz
work. The upstream identity and the verification record are held in the private
licensing record for this project.

---

## 4. Trademarks and product names

"OceanLabz", "HeyNonu" and the OceanLabz logo (`src/main/src/assets/logo_oceanlabz.h`)
are marks of OceanLabz. No trademark rights are granted by the source licenses.
Product names of third-party hardware vendors (ESP32-S3, INMP441, MAX98357A,
ST7735, WS2812B, microSD) are used descriptively only.
