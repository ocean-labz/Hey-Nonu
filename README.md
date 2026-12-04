# HeyNonu Firmware by OceanLabz

ESP32-S3 firmware for the **OceanLabz AI Explorer S3**, a voice-controlled
educational companion. The device records a spoken request from a push-to-talk
button, sends it to a speech-to-text service, resolves the result into an intent
(play media from the SD card, change a setting, or hold a conversation), and
answers through the speaker while driving a small colour TFT.

This directory is a self-contained **Arduino IDE** sketch project. The sketch is
[`src/main`](src/main); all sources live below it.

Licensing is split in two: [`LICENSE`](LICENSE) covers the code OceanLabz owns,
and [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md) records third-party and
adapted components.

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
| **Cloud link** | HTTPS REST for heartbeat/analytics/OTA, MQTT for commands and status |
| **Extensibility** | Hardware modules implement the contract in [`src/main/src/custom_devices/README.md`](src/main/src/custom_devices/README.md); an on-device MCP server exposes device tools |

Architecture, manager responsibilities, tasks and state machines are documented
in [`docs/FIRMWARE_DESIGN.md`](docs/FIRMWARE_DESIGN.md).

### Naming

The product name is **HeyNonu Firmware by OceanLabz**. The user-visible default
device name and setup access point use that name for newly provisioned or
factory-reset units only:

- new device name prefix: `HeyNonu` (e.g. `HeyNonu-A1B2`)
- setup access point prefix: `HeyNonu-Setup-`

A device that is already provisioned keeps the name stored in NVS; the firmware
never rewrites an existing device name. Internal protocol identifiers are a
separate, frozen contract — see §7.

---

## 2. Supported board and hardware

A single target is supported: the **OceanLabz AI Explorer S3** (ESP32-S3).
Pins are defined in exactly one place — [`src/main/src/config/pins.h`](src/main/src/config/pins.h) —
and wiring is documented in [`docs/HARDWARE.md`](docs/HARDWARE.md).

| Component | Part | Interface |
|-----------|------|-----------|
| MCU module | ESP32-S3 (see requirements below) | — |
| Microphone | INMP441 | I²S RX, port 0 (WS 39, SCK 40, SD 41) |
| Speaker amp | MAX98357A | I²S TX, port 1 (LRCK 21, BCLK 48, DIN 47) |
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
   | Partition Scheme | any | overridden by the sketch-local `partitions.csv` |

5. Upload.

`src/main/build_opt.h` (see §6) only carries the **feature toggles**. Flash size,
PSRAM and USB CDC come from the menus above, because an Arduino build has no
other place to set them.

---

## 6. `build_opt.h` and `partitions.csv`

### `src/main/build_opt.h`

The ESP32 Arduino core automatically applies a file named `build_opt.h` sitting
next to the sketch as extra compiler flags. This one carries the feature
toggles:

```
-DCONFIG_LOCAL_AI=1
-DCONFIG_CLOUD_AI=0
-DCONFIG_MQTT=1
-DCONFIG_OTA=1
-DCONFIG_LOG_LEVEL=3
```

It exists so the build enables exactly these features. **Do not delete it**:
without it, the sketch silently compiles a different feature set.

### `src/main/partitions.csv`

The ESP32 core auto-detects a `partitions.csv` in the sketch folder and uses it
instead of the partition scheme selected in the Tools menu:

| Partition | Type | Offset | Size |
|-----------|------|--------|------|
| `nvs` | data / nvs | 0x9000 | 0x6000 |
| `phy_init` | data / phy | 0xf000 | 0x1000 |
| `factory` | app / factory | 0x10000 | 0x300000 (3 MB) |
| `ota_0` | app / ota_0 | 0x310000 | 0x300000 |
| `ota_1` | app / ota_1 | 0x610000 | 0x300000 |
| `spiffs` | data / spiffs | 0x910000 | 0x60000 |

Keep this file: the default menu schemes give the app slot far less than the
3 MB the image needs. NVS (0x9000) and `phy_init` (0xf000) keep their stock
offsets, so Wi-Fi credentials, pairing and device configuration survive a
reflash that only changes the app slots.

> **After a partition-table change:** every partition after `factory` moves, so
> the first upload must write the **full image**, not just the app partition. A
> normal IDE *Upload* writes the table along with the app; a partial or OTA-style
> write does not.

---

## 7. Runtime credentials and configuration

**No credentials are compiled into the firmware.** Every runtime secret is
provisioned on the device and stored in NVS (namespace `kids_cfg`):

| Item | How it is set |
|------|---------------|
| Wi-Fi SSID / password | Captive portal on first boot, or BOOT-button recovery at startup (`HeyNonu-Setup-…` access point) |
| Device identity, pairing token | Pairing flow with a 6-digit OTP shown on the TFT |
| Backend URL / MQTT host | Backend heartbeat, or compiled defaults in `src/main/src/config/defaults.h` |
| AI provider, TTS/STT models | Backend heartbeat → NVS |
| **AI API key** | Backend heartbeat → NVS key `ai_api_key`; read only through `ConfigManager` and passed to HTTPS calls in memory |

Practical rules:

- Never write real credentials into `defaults.h` or any tracked file. Commit a
  placeholder and set the real value on the device.
- `defaults.h` ships **non-routable placeholders** (RFC 5737 `192.0.2.10`) for the
  local-development backend and AI bridge. The runtime AI address comes from NVS
  key `ai_endpoint` (written by the backend heartbeat) — set it there, or edit
  `defaults.h` locally for a LAN-only build.
- Production backend and MQTT settings (`https://heynonu.com`) are compiled in
  and are not secret.
- Keys are never logged: `ConfigManager` returns them for in-memory use only, and
  the logger is used with metadata only.
- `firmware/.gitignore` excludes build logs, local serial captures and `.env*`
  files. Serial captures routinely contain the LAN address and SSID of the
  network you tested on — keep them out of version control.

### API key storage and loading (NVS)

`ConfigManager` (`src/main/src/managers/ConfigManager.{h,cpp}`) wraps the NVS
namespace `kids_cfg`. The key is written with `setString(KEY_AI_API_KEY, …)` when
the backend pushes the device's AI configuration, and read with
`getString(KEY_AI_API_KEY, "")` immediately before each outbound AI request. It
is never persisted to the SD card, never printed, and not part of any log line.
A factory reset clears the namespace, so the device re-pairs and re-fetches its
configuration.

### Frozen identifiers — do not rename

These are compatibility contracts with devices already in the field, with the
backend and with the local development tooling. Renaming any of them breaks
existing devices or peers, and is **not** part of a branding change:

| Contract | Value |
|----------|-------|
| NVS namespaces | `kids_cfg`, `kids_analytics` |
| Device ID prefix | `KIDS` (e.g. `KIDS-1A2B3C`) |
| Setup recovery hostnames | `ai-kids-backend.local`, `ai-kids-bridge.local` |
| mDNS device hostname | `ai-kids-device.local` |
| Discovery beacon prefixes | `AI_KIDS_BACKEND_V1:`, `AI_KIDS_BRIDGE_V1:` |
| MQTT topics, pairing keys, persisted NVS keys | as implemented |
| Pre-existing device names and room names | never rewritten by the firmware |

---

## 8. Documentation

| Document | Contents |
|----------|----------|
| [`docs/FIRMWARE_DESIGN.md`](docs/FIRMWARE_DESIGN.md) | Managers, event bus, boot sequence, FreeRTOS tasks, state machines, memory budget |
| [`docs/HARDWARE.md`](docs/HARDWARE.md) | Bill of materials, authoritative pin map, I²S configuration, wiring and power notes |
| [`src/main/src/custom_devices/README.md`](src/main/src/custom_devices/README.md) | Contract for adding a hardware module (e.g. an RGB LED) |
| [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md) | Licenses and notices for third-party and adapted components |
| [`LICENSE`](LICENSE) | MIT grant and its scope |

The two documents in `docs/` describe the firmware and hardware only. Server,
dashboard, database and authentication documentation is deliberately not part of
this repository.

---

## 9. Troubleshooting

| Symptom | Cause / fix |
|---------|-------------|
| Device boot-loops right after flashing | 8 MB / no-PSRAM module, or a partition table built for 16 MB — check the module and Flash Size |
| Upload fails at 921600 | Slow USB bridge; drop Upload Speed to 460800 |
| Image too large to fit | App slot is 3 MB; check `src/main/partitions.csv` is present, not a stock menu scheme |
| Serial output empty in the IDE | USB CDC On Boot is disabled, or the monitor is on the wrong port |
| Device stuck "Offline" in the dashboard | Backend/MQTT host unreachable — usually the LAN address changed (DHCP); re-provision |
| Wi-Fi cannot connect after a network change | Hold BOOT during the startup window to re-open the setup hotspot |

---

## 10. License and contributing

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
