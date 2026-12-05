# Firmware Overview — HeyNonu Firmware by OceanLabz

> A short guide to what the firmware does and how it behaves day to day.
> For installing and building, see [`../README.md`](../README.md). For pins and
> wiring, see [`HARDWARE.md`](HARDWARE.md).

---

## 1. How the device works

Every interaction follows the same simple loop:

1. **You speak** — hold the BOOT button and talk. The device notices when you
   stop and finishes the recording on its own.
2. **The request is understood** — the recording is turned into text, either on
   your home network or by a cloud service, and the text is matched to an
   action.
3. **The device answers** — it plays the requested audio and/or replies through
   the speaker, and shows what it is doing on the screen.

When nothing is happening, the device sits idle and waits for the next request.

## 2. What you can ask for

- **Play something** — by title or topic, using your own audio files on the SD
  card. Names do not need to be exact; close matches are accepted.
- **Control playback** — stop, pause, resume, repeat, next, previous.
- **Adjust the device** — louder, quieter, and other everyday settings.

Your media stays on the SD card. Supported formats are **MP3 and WAV**, and a
playlist can play in single, loop, repeat, playlist or random order.

## 3. Automatic behaviour

- **Scheduled playback** — listening sessions can be set to start at a chosen
  time and day, even with no one giving a voice command.
- **Settings follow you** — changes made from the parent dashboard (volume,
  brightness, timer, and similar) are saved on the device and re-applied after
  a restart.
- **Firmware updates** — the device can check for and install a new firmware
  version over the network without needing a cable.

## 4. What is stored, and where

| Stored on the device | Stored elsewhere |
|----------------------|------------------|
| Media files (SD card) | Settings and schedules (parent dashboard) |
| Wi-Fi and pairing details | Listening statistics (parent dashboard) |

Listening statistics are **usage metadata only** — what was played, when, and
for how long. Audio recordings are never uploaded for storage, and the device
never shows or prints your passwords or API keys.

## 5. When something goes wrong

- **Wi-Fi drops** — the device reconnects in the background. If it cannot, it
  briefly opens its setup network so you can enter new credentials.
- **No SD card** — playback is paused and the screen shows a warning until a
  card is re-inserted.
- **Speech service unreachable** — the device says so out loud and returns to
  idle rather than hanging.
- **Update interrupted** — the previous working firmware is kept, so a failed
  update does not leave the device unusable.

## 6. Starting over

A factory reset clears saved Wi-Fi, pairing and settings, and the device then
walks you through setup and pairing again. Your audio files on the SD card are
not touched.

## 7. Related documents

- [`../README.md`](../README.md) — build, board settings and first-time setup
- [`HARDWARE.md`](HARDWARE.md) — pin map and wiring
- [`../THIRD_PARTY_NOTICES.md`](../THIRD_PARTY_NOTICES.md) — third-party components
