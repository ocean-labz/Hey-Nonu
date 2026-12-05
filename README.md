# HeyNonu Firmware by OceanLabz

ESP32-S3 firmware for the **OceanLabz AI Explorer S3**, a voice-controlled
educational companion. The device records a spoken request from a push-to-talk
button, sends it to a speech-to-text service, resolves the result into an intent
(play media from the SD card, change a setting, or hold a conversation), and
answers through the speaker while driving a small colour TFT.



---

## 1. What the firmware does

| Area | Behaviour |
|------|-----------|
| **Voice input** | BOOT button (GPIO 0) push-to-talk; adaptive VAD detects end of speech and finalizes the recording |
| **Speech pipeline** | Local/LAN speech-to-text, optional LLM turn, then text-to-speech playback |
| **Media playback** | MP3 (minimp3, vendored) and WAV from the SD card, with single / loop / playlist / repeat / random modes |
| **Voice commands** | "play ABC", "stop", "next", volume and brightness control, with fuzzy matching over the SD media index |
| **Display** | 1.8" ST7735 TFT state machine: boot → setup → pairing → idle → listening → processing → playing |
| **Provisioning** | First boot opens a SoftAP (`HeyNonu-Setup-…`) with a captive portal for Wi-Fi credentials |
| **Pairing** | 6-digit OTP shown on the TFT, verified against the backend |


---

## 2. Supported board and hardware

A single target is supported: the **OceanLabz AI Explorer S3** (ESP32-S3).
Pins are defined in exactly one place — [`src/main/src/config/pins.h`](src/main/src/config/pins.h) —
and wiring is documented in [`docs/HARDWARE.md`](docs/HARDWARE.md).

| Component | Part | Interface |
|-----------|------|-----------|
| MCU module | ESP32-S3 (see requirements below) | — |
| Microphone | INMP441 | I²S, port 0 (WS 39, SCK 40, SD 41) |
| Speaker amp | MAX98357A | I²S, port 1 (LRCK 21, BCLK 48, DIN 47) |
| Display | 1.8" ST7735 TFT, 128×160 | SPI/FSPI (CS 45, DC 38, RST 1, MOSI 44, CLK 43, BL 42) |
| Storage | microSD (FAT32) | SD_MMC 1-bit (CMD 3, CLK 2, D0 46) |
| Status LED | WS2812B | GPIO 14 |

### Required ESP32-S3 module specifications

The module **must** be an **N16R8-class part — 16 MB flash and 8 MB OPI PSRAM**:

- **16 MB flash** is required by the partition table
  ([`src/main/partitions.csv`](src/main/partitions.csv)): three 3 MB app slots
  plus NVS, PHY and a SPIFFS data partition end near 0x970000. An 8 MB module
  cannot hold this layout and the device will not boot.
- **8 MB PSRAM in OPI (octal) mode** is required because the audio paths
  allocate large buffers with `ps_malloc()`. Select **OPI PSRAM** in the IDE
  board menu; a module without OPI PSRAM will fail to boot or crash when
  recording.

A plain `ESP32-S3-DevKitC-1-N8` (8 MB flash, no PSRAM) is **not** supported.

---

## 3. Tools and libraries

| Tool | Version used |
|------|--------------|
| Arduino IDE | 2.x |
| **esp32 by Espressif Systems** board package | 2.0.x (the version this firmware was developed against) |
| USB driver | CP210x / native USB-Serial-JTAG, depending on the board's USB bridge |

The source tree also compiles on 3.x cores: `src/main/src/utils/mdns_resolver.cpp`
selects the mDNS accessor at compile time for either core generation.

Libraries are installed through *Library Manager* (see §5). Versions used:

| Library | Version |
|---------|---------|
| Adafruit ST7735 and ST7789 Library | ≥ 1.11.0 |
| Adafruit GFX Library | ≥ 1.11.9 |
| ArduinoJson | 7.x |
| PubSubClient | 2.8 |
| TJpg_Decoder | 1.1.0 |

**FastLED is not required.** The WS2812B status LED is driven by the core's own
RMT peripheral (see `src/main/src/custom_devices/RgbLed/`); FastLED is not
referenced by any source file and should not be installed.

`minimp3` is not a library dependency — it is vendored in
`src/main/src/managers/minimp3.h` (CC0). All libraries remain under their own
licenses — see [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md).

---

## 4. Opening the correct sketch folder

Open the **folder** `firmware/src/main`, not the `.ino` file:

- Arduino IDE requires the sketch folder name to match the `.ino` filename —
  here `src/main/main.ino` satisfies that, so the folder opens as the sketch.
- `arduino-cli` users can target it directly:
  `arduino-cli compile --fqbn esp32:esp32:esp32s3 firmware/src/main`.
- Opening a parent directory (`firmware/`) will **not** work: the IDE looks for
  a `.ino` matching the folder name and finds none.
- Includes inside the sources use an explicit `"src/..."` prefix (the sketch root
  is on the include path), so the tree must keep its current layout.

---

## 5. Board settings and upload

1. Install the **esp32 by Espressif Systems** board package (2.0.x) via
   *Boards Manager*.
2. Install the libraries listed in §3 via *Library Manager*.
3. Open `firmware/src/main` (see §4).
4. Tools → Board → **ESP32S3 Dev Module**, then set:

   | Menu | Value | Why |
   |------|-------|-----|
   | Flash Size | **16MB (128Mb)** | required by the partition table |
   | PSRAM | **OPI PSRAM** | the audio buffers are allocated in octal PSRAM |
   | USB CDC On Boot | **Enabled** | `ARDUINO_USB_CDC_ON_BOOT=1` / `ARDUINO_USB_MODE=1` |
   | CPU Frequency | 240MHz (WiFi) | default target speed |
   | Upload Speed | 921600 | serial upload rate; drop to 460800 on a slow bridge |
   | Partition Scheme |  | Huge APP(3MB No OTA)  |

5. Upload.

---


## 6. License and contributing

OceanLabz-authored code is released under the MIT license — see
[`LICENSE`](LICENSE). That grant covers only material OceanLabz owns or is
authorised to license; it is not a blanket license over the whole repository.

- `minimp3`, vendored in `src/main/src/managers/minimp3.h`, is dedicated to the
  public domain (CC0) by its authors.
- Library dependencies (`Adafruit_ST7735`, `Adafruit_GFX`, `ArduinoJson`,
  `PubSubClient`, `TJpg_Decoder`, the ESP32 Arduino core) are not vendored; they
  are installed with the Library Manager and remain under their own licenses.
- [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md) §3 lists the files written
  with reference to an external ESP32 voice-assistant project. They are part of
  this project and are covered by the same MIT terms; provenance is recorded
  there and in the private licensing record.

Contributions are accepted under the same MIT terms. By opening a pull request
you confirm you wrote the code or have the right to submit it, and that you have
not copied it from a source whose license forbids it.
