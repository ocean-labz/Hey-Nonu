/**
 * AudioManager.cpp — MP3/WAV playback via I²S (MAX98357A).
 * See: docs/FIRMWARE_DESIGN.md §4.6, docs/HARDWARE.md §2.3
 *
 * Reuse: decode loop + playlist scan + I²S setup from 01_mp3_player.ino
 *
 * IMPORTANT: minimp3's internal scratch buffer (~13 KB) is declared
 * `static` inside mp3dec_decode_frame() in minimp3.h so it lands in BSS
 * instead of on the playback task stack. This lets the audio task run with
 * a modest stack (12 KB). Do NOT remove that `static` qualifier.
 */
#include "AudioManager.h"
#include "src/config/pins.h"
#include "src/config/defaults.h"
#include "src/utils/logger.h"
#include "EventBus.h"
#include "SDManager.h"
#include "src/assets/test_sound_mp3.h"
#include "src/assets/voice_prompts.h"

// ─── Test-sound preview MP3 ──────────────────────────────────────────────────
// SD paths where embedded MP3s are materialized on first use, then played
// through the standard MP3 decoder. The test-sound preview lets the parent
// hear exactly what their selected volume will produce; the onboarding voice
// prompts play when a freshly flashed device has no Wi-Fi yet.
static const char *const kTestSoundSdPath = "/sdcard/system/playing-test-sound.mp3";
static const char *const kSetupPromptSdPath = "/sdcard/system/setup-prompt.mp3";
static const char *const kConnectedPromptSdPath = "/sdcard/system/connected-prompt.mp3";
static const char *const kOtpIntroSdPath = "/sdcard/system/otp-intro.mp3";
static const char *const kOtpDigitSdPath = "/sdcard/system/otp-digit.mp3";  // scratch, reused per digit
static const char *const kOtpOutroSdPath = "/sdcard/system/otp-outro.mp3";
// AI reminder alert: the built-in chime the backend syncs into the Reminders
// category (played by name "AI Reminder"). How the reminder announces (chime
// vs AI TTS voice) is controlled by reminderVoiceMode.
static const char *const kPreferredReminderChime = "/sdcard/Reminders/AI Reminder.mp3";

#include <driver/i2s.h>
#include <SD_MMC.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

// minimp3 — patched, vendored in lib/
// MINIMP3_NO_SIMD  — disable x86 SIMD paths (irrelevant on ESP32, eliminates
//                    detection code & vector locals that can cause issues)
// MINIMP3_ONLY_MP3 — disable Layer 1 / Layer 2 decoding (we only play .mp3,
//                    saves ~2 KB of code). Matches 01_mp3_player reference.
#define MINIMP3_IMPLEMENTATION
#define MINIMP3_NO_STDIO
#define MINIMP3_NO_SIMD
#define MINIMP3_ONLY_MP3
#include "minimp3.h"

// ─── Static members ──────────────────────────────────────────────────────────
PlaybackState AudioManager::s_state = PlaybackState::STOPPED;
volatile bool AudioManager::s_lastPlaybackSucceeded = false;
PlaybackMode AudioManager::s_mode = PlaybackMode::SINGLE;
int AudioManager::s_volume = DEFAULT_VOLUME;
int AudioManager::s_currentTrack = 0;
std::vector<String> AudioManager::s_playlist;
String AudioManager::s_currentFile = "";
TaskHandle_t AudioManager::s_taskHandle = nullptr;
bool AudioManager::s_i2sInitialized = false;
SemaphoreHandle_t AudioManager::s_mutex = nullptr;
SemaphoreHandle_t AudioManager::s_pcmOutputMutex = nullptr;
volatile bool AudioManager::s_pcmStreamActive = false;
volatile bool AudioManager::s_pcmStreamCancelled = false;
volatile bool AudioManager::s_decoderActive = false;
volatile uint32_t AudioManager::s_pcmStreamGeneration = 0;
TaskHandle_t AudioManager::s_pcmStreamOwner = nullptr;
volatile size_t AudioManager::s_pcmStreamPlayedBytes = 0;
volatile uint32_t AudioManager::s_positionMs = 0;
volatile uint32_t AudioManager::s_durationMs = 0;
volatile uint8_t AudioManager::s_playbackProgress = 0;
volatile bool AudioManager::s_connectionChimePending = false;
volatile bool AudioManager::s_listeningChimePending = false;
volatile bool AudioManager::s_testSoundPending = false;
volatile bool AudioManager::s_setupPromptPending = false;
volatile bool AudioManager::s_connectedPromptPending = false;
volatile bool AudioManager::s_reminderAlertActive = false;
volatile char AudioManager::s_otpDigits[9] = {0};
volatile bool AudioManager::s_voicePromptCancelled = false;

// Per-digit clips of the OTP announcement, indexed by numeric digit value.
struct OtpDigitClip {
  const unsigned char *data;
  uint32_t size;
};
static const OtpDigitClip kOtpDigitClips[10] = {
  {OTP_PROMPT_DIGIT0_MP3_DATA, OTP_PROMPT_DIGIT0_MP3_SIZE},
  {OTP_PROMPT_DIGIT1_MP3_DATA, OTP_PROMPT_DIGIT1_MP3_SIZE},
  {OTP_PROMPT_DIGIT2_MP3_DATA, OTP_PROMPT_DIGIT2_MP3_SIZE},
  {OTP_PROMPT_DIGIT3_MP3_DATA, OTP_PROMPT_DIGIT3_MP3_SIZE},
  {OTP_PROMPT_DIGIT4_MP3_DATA, OTP_PROMPT_DIGIT4_MP3_SIZE},
  {OTP_PROMPT_DIGIT5_MP3_DATA, OTP_PROMPT_DIGIT5_MP3_SIZE},
  {OTP_PROMPT_DIGIT6_MP3_DATA, OTP_PROMPT_DIGIT6_MP3_SIZE},
  {OTP_PROMPT_DIGIT7_MP3_DATA, OTP_PROMPT_DIGIT7_MP3_SIZE},
  {OTP_PROMPT_DIGIT8_MP3_DATA, OTP_PROMPT_DIGIT8_MP3_SIZE},
  {OTP_PROMPT_DIGIT9_MP3_DATA, OTP_PROMPT_DIGIT9_MP3_SIZE},
};

// Static buffers (off-stack per minimp3 requirements).
// MP3 input buffer is 4 KB to match the working 01_mp3_player reference —
// a 2 KB buffer can lose frames that span buffer boundaries.
uint8_t  AudioManager::s_mp3Buf[4096];
int16_t  AudioManager::s_pcmBuf[1152 * 2];
int16_t  AudioManager::s_monoBuf[1152];
int16_t  AudioManager::s_scaledBuf[1152];   // volume-scaled output (static, no malloc)
uint32_t AudioManager::s_currentSampleRate = 0;

// minimp3 decoder (must be static). NOTE: minimp3's ~13 KB scratch
// buffer is declared `static` inside mp3dec_decode_frame() in minimp3.h,
// so it lives in BSS — no separate scratch buffer is needed here.
static mp3dec_t s_mp3dec;

bool AudioManager::begin() {
  LOG_I(LOG_TAG_AUDIO, "Initializing AudioManager...");

  mp3dec_init(&s_mp3dec);

  // Install I²S driver at a default rate; configureI2S() will reconfigure
  // it to the actual sample rate when the first audio frame is decoded.
  if (!configureI2S(44100)) {
    LOG_E(LOG_TAG_AUDIO, "I²S init failed");
    return false;
  }

  s_i2sInitialized = true;
  s_volume = DEFAULT_VOLUME;

  // Separate locks: state changes remain responsive while the output mutex
  // serializes I²S reconfiguration, its shared scaling buffer, and direct PCM.
  if (!s_mutex) s_mutex = xSemaphoreCreateMutex();
  if (!s_pcmOutputMutex) s_pcmOutputMutex = xSemaphoreCreateMutex();
  if (!s_mutex || !s_pcmOutputMutex) {
    LOG_E(LOG_TAG_AUDIO, "Audio mutex creation failed");
    return false;
  }

  LOG_I(LOG_TAG_AUDIO, "AudioManager ready (volume=%d)", s_volume);
  return true;
}

// ─── I²S configuration ───────────────────────────────────────────────────────
// Matches the working 01_mp3_player reference: use_apll = false (APLL can
// introduce clock jitter/noise on the ESP32-S3), and the driver is fully
// uninstalled + reinstalled when the sample rate changes (i2s_set_sample_rates
// alone does not reliably reconfigure the clock tree and can cause distortion).
bool AudioManager::configureI2S(uint32_t sampleRate) {
  // Already configured at this rate — nothing to do.
  if (s_i2sInitialized && s_currentSampleRate == sampleRate) {
    return true;
  }

  // Track whether we are about to do an uninstall+install cycle so we can
  // restore GPIO 0 afterward (the BOOT button strapping pin is corrupted
  // by the GPIO matrix register writes during that cycle on ESP32-S3).
  bool didReinstall = s_i2sInitialized;

  // Uninstall the existing driver so the new sample rate takes effect cleanly.
  if (s_i2sInitialized) {
    i2s_driver_uninstall((i2s_port_t)I2S_SPEAKER_PORT);
    s_i2sInitialized = false;
    s_currentSampleRate = 0;
  }

  i2s_config_t i2sConfig = {
    .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX),
    .sample_rate = sampleRate,
    .bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT,
    .channel_format = I2S_CHANNEL_FMT_ONLY_LEFT,
    .communication_format = I2S_COMM_FORMAT_STAND_I2S,
    .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
    .dma_buf_count = SPK_DMA_BUFFERS,
    .dma_buf_len = SPK_DMA_BUF_LEN,
    .use_apll = false,
    .tx_desc_auto_clear = true,
    .fixed_mclk = 0,
  };

  i2s_pin_config_t pinConfig = {
    .bck_io_num = SPEAKER_BCLK,
    .ws_io_num = SPEAKER_LRCK,
    .data_out_num = SPEAKER_DIN,
    .data_in_num = I2S_PIN_NO_CHANGE,
  };

  esp_err_t err = i2s_driver_install((i2s_port_t)I2S_SPEAKER_PORT, &i2sConfig, 0, nullptr);
  if (err != ESP_OK) {
    LOG_E(LOG_TAG_AUDIO, "I²S driver install failed: %s", esp_err_to_name(err));
    return false;
  }

  err = i2s_set_pin((i2s_port_t)I2S_SPEAKER_PORT, &pinConfig);
  if (err != ESP_OK) {
    LOG_E(LOG_TAG_AUDIO, "I²S set pin failed: %s", esp_err_to_name(err));
    return false;
  }

  s_i2sInitialized = true;
  s_currentSampleRate = sampleRate;

  // Restore GPIO 0 (BOOT button) after an I²S driver reinstall.
  // On ESP32-S3 the GPIO matrix register writes during i2s_driver_uninstall
  // + i2s_driver_install corrupt this strapping pin, making it unresponsive
  // until reboot. Reasserting INPUT_PULLUP restores the pin function register
  // and recovers the BOOT button immediately.
  if (didReinstall) {
    pinMode(BOOT_BUTTON_PIN, INPUT_PULLUP);
    LOG_I(LOG_TAG_AUDIO, "GPIO %d (BOOT) restored after I²S reinstall", BOOT_BUTTON_PIN);
  }

  LOG_I(LOG_TAG_AUDIO, "I²S configured: %lu Hz, port=%d, BCLK=%d, LRCK=%d, DIN=%d, apll=off",
    (unsigned long)sampleRate, I2S_SPEAKER_PORT, SPEAKER_BCLK, SPEAKER_LRCK, SPEAKER_DIN);
  return true;
}

bool AudioManager::beginPcmStream() {
  if (!s_i2sInitialized || !s_pcmOutputMutex) return false;
  if (s_pcmStreamActive && s_pcmStreamOwner == xTaskGetCurrentTaskHandle()) return true;
  const TickType_t waitStart = xTaskGetTickCount();
  while ((xTaskGetTickCount() - waitStart) < pdMS_TO_TICKS(2000)) {
    if (xSemaphoreTake(s_pcmOutputMutex, 0) == pdTRUE) {
      // The decoder claims this lock before marking itself active. Holding it
      // prevents a new decoder from starting while the stream reserves I²S.
      if (!s_pcmStreamActive && !s_decoderActive && s_state == PlaybackState::STOPPED) {
        s_pcmStreamOwner = xTaskGetCurrentTaskHandle();
        s_pcmStreamCancelled = false;
        s_pcmStreamGeneration++;
        s_pcmStreamPlayedBytes = 0;  // fresh stream — zero the played-bytes meter
        s_pcmStreamActive = true;
        return true;  // keep the output mutex for the entire direct stream
      }
      const bool canWaitForDecoder = !s_pcmStreamActive &&
                                     (s_decoderActive || s_state == PlaybackState::STOPPED);
      xSemaphoreGive(s_pcmOutputMutex);
      if (!canWaitForDecoder) return false;
    }
    vTaskDelay(pdMS_TO_TICKS(5));
  }
  return false;
}

void AudioManager::endPcmStream() {
  if (!s_pcmStreamActive || s_pcmStreamOwner != xTaskGetCurrentTaskHandle()) return;
  s_pcmStreamGeneration++;
  s_pcmStreamActive = false;
  s_pcmStreamCancelled = false;
  s_pcmStreamOwner = nullptr;
  xSemaphoreGive(s_pcmOutputMutex);
}

size_t AudioManager::getPcmStreamPlayedBytes() {
  return s_pcmStreamPlayedBytes;
}

size_t AudioManager::writePcm(const int16_t *data, size_t samples, int sampleRate) {
  if (!s_pcmOutputMutex) return 0;
  const TaskHandle_t currentTask = xTaskGetCurrentTaskHandle();
  const bool streamOwner = s_pcmStreamActive && s_pcmStreamOwner == currentTask;
  if (!streamOwner && s_pcmStreamActive) return 0;
  if (!streamOwner && xSemaphoreTake(s_pcmOutputMutex, portMAX_DELAY) != pdTRUE) return 0;
  // Recheck after waiting: a direct stream may have reserved I²S while the
  // audio task was blocked for the output lock. Abort that stale frame rather
  // than appending audio from another source to the response.
  if (!streamOwner && s_pcmStreamActive) {
    xSemaphoreGive(s_pcmOutputMutex);
    return 0;
  }
  size_t accepted = writePcmInternal(data, samples, sampleRate);
  if (!streamOwner) xSemaphoreGive(s_pcmOutputMutex);
  return accepted;
}

size_t AudioManager::writePcmInternal(const int16_t *data, size_t samples, int sampleRate) {
  // Reconfigure I²S (full uninstall/reinstall) if the sample rate changed.
  // This matches the 01_mp3_player reference and avoids the distortion that
  // i2s_set_sample_rates() alone can introduce.
  if (!data || samples == 0 || sampleRate <= 0 || !configureI2S((uint32_t)sampleRate)) {
    return 0;
  }
  if (s_pcmStreamActive && s_pcmStreamOwner == xTaskGetCurrentTaskHandle() &&
      s_pcmStreamCancelled) {
    i2s_zero_dma_buffer((i2s_port_t)I2S_SPEAKER_PORT);
    return 0;
  }

  // Volume scaling using a static buffer (no malloc — avoids heap
  // fragmentation and the CPU/latency overhead of per-frame allocation).
  // Integer math: vol is 0–21, so scale = vol / 21.
  int vol = s_volume;
  const int16_t *outBuf;
  size_t bytesToWrite = samples * sizeof(int16_t);

  if (vol >= 21) {
    // Full volume — write directly, no scaling needed (matches reference).
    outBuf = data;
  } else if (vol <= 0) {
    // Muted — write silence to keep the I²S clock running (avoids clicks).
    memset(s_scaledBuf, 0, bytesToWrite);
    outBuf = s_scaledBuf;
  } else {
    // Scale into the static buffer using integer math.
    for (size_t i = 0; i < samples; i++) {
      s_scaledBuf[i] = (int16_t)((data[i] * vol) / 21);
    }
    outBuf = s_scaledBuf;
  }

  size_t bytesWritten = 0;
  esp_err_t err = i2s_write((i2s_port_t)I2S_SPEAKER_PORT, outBuf, bytesToWrite, &bytesWritten, portMAX_DELAY);
  if (err == ESP_OK) {
    // Stream-level played-bytes meter — visibility for the chunk-resilience
    // logic in ConversationManager: has ANY audio of this response reached I²S?
    s_pcmStreamPlayedBytes += bytesWritten;
  }
  if (err != ESP_OK) {
    LOG_E(LOG_TAG_AUDIO, "I²S PCM write failed: %s", esp_err_to_name(err));
  } else if (bytesWritten != bytesToWrite) {
    LOG_E(LOG_TAG_AUDIO, "I²S PCM short write: %u/%u bytes",
          (unsigned)bytesWritten, (unsigned)bytesToWrite);
  }
  return bytesWritten / sizeof(int16_t);
}

bool AudioManager::waitForPcmDrain(uint32_t sampleRate) {
  if (!s_i2sInitialized || sampleRate == 0) return false;
  // Legacy ESP-IDF i2s_write is blocking until the data is copied to DMA,
  // not until the final sample leaves the peripheral. Wait for a full upper
  // bound of DMA descriptors plus one partial descriptor to reach the amp.
  const uint64_t queuedMs =
      ((uint64_t)(SPK_DMA_BUFFERS + 1) * SPK_DMA_BUF_LEN * 1000ULL + sampleRate - 1) /
      sampleRate;
  const TickType_t start = xTaskGetTickCount();
  const TickType_t waitTicks = pdMS_TO_TICKS((uint32_t)queuedMs + 2);
  while ((xTaskGetTickCount() - start) < waitTicks) {
    if (s_pcmStreamActive && s_pcmStreamOwner == xTaskGetCurrentTaskHandle() &&
        s_pcmStreamCancelled) {
      i2s_zero_dma_buffer((i2s_port_t)I2S_SPEAKER_PORT);
      return false;
    }
    vTaskDelay(pdMS_TO_TICKS(5));
  }
  if (s_pcmStreamActive && s_pcmStreamOwner == xTaskGetCurrentTaskHandle() &&
      s_pcmStreamCancelled) {
    i2s_zero_dma_buffer((i2s_port_t)I2S_SPEAKER_PORT);
    return false;
  }
  return true;
}

// ─── Playback control ────────────────────────────────────────────────────────

bool AudioManager::playFile(const String &path) {
  // A queued preview must never fire after media starts — drop it.
  s_testSoundPending = false;
  resetPlaybackProgress();
  s_lastPlaybackSucceeded = false;
  if (s_mutex) xSemaphoreTake(s_mutex, portMAX_DELAY);
  s_playlist.clear();
  s_playlist.push_back(path);
  s_currentTrack = 0;
  s_mode = PlaybackMode::SINGLE;
  s_state = PlaybackState::PLAYING;
  s_currentFile = path;
  if (s_mutex) xSemaphoreGive(s_mutex);

  LOG_I(LOG_TAG_AUDIO, "Play: %s", path.c_str());
  EventBus::publish(EventTopic::PlaybackStarted);
  return true;
}

bool AudioManager::playPlaylist(const std::vector<String> &paths, PlaybackMode mode) {
  if (paths.empty()) return false;

  // A queued preview must never fire after media starts — drop it.
  s_testSoundPending = false;
  resetPlaybackProgress();
  if (s_mutex) xSemaphoreTake(s_mutex, portMAX_DELAY);
  s_playlist = paths;
  s_currentTrack = 0;
  s_mode = mode;
  s_state = PlaybackState::PLAYING;
  s_currentFile = s_playlist[0];
  if (s_mutex) xSemaphoreGive(s_mutex);

  LOG_I(LOG_TAG_AUDIO, "Play playlist: %u tracks, mode=%d",
    (unsigned)s_playlist.size(), (int)mode);
  EventBus::publish(EventTopic::PlaybackStarted);
  return true;
}

void AudioManager::stop() {
  s_testSoundPending = false;
  // Cancel a direct Groq stream as well as regular playback. Signal the owner
  // before taking the state lock, then let it clear I²S under its reservation.
  if (s_pcmStreamActive) {
    s_pcmStreamGeneration++;
    s_pcmStreamCancelled = true;
    if (s_mutex) xSemaphoreTake(s_mutex, portMAX_DELAY);
    const bool wasStopped = s_state == PlaybackState::STOPPED;
    s_state = PlaybackState::STOPPED;
    if (s_mutex) xSemaphoreGive(s_mutex);
    if (!wasStopped) {
      LOG_I(LOG_TAG_AUDIO, "Direct PCM stream cancelled");
      EventBus::publish(EventTopic::PlaybackStopped);
    }
    return;
  }
  if (s_mutex) xSemaphoreTake(s_mutex, portMAX_DELAY);
  if (s_state == PlaybackState::STOPPED) {
    if (s_mutex) xSemaphoreGive(s_mutex);
    return;
  }

  s_state = PlaybackState::STOPPED;
  if (s_mutex) xSemaphoreGive(s_mutex);
  LOG_I(LOG_TAG_AUDIO, "Stop");
  EventBus::publish(EventTopic::PlaybackStopped);

  // Clear I²S buffer after any in-flight file write has finished. A live
  // direct stream takes the early return above and owns its own cancellation.
  // The decoder owns the output mutex while writing PCM. Wait for its state
  // transition to complete, then clear DMA while excluding any new owner.
  if (s_i2sInitialized && s_pcmOutputMutex &&
      xSemaphoreTake(s_pcmOutputMutex, portMAX_DELAY) == pdTRUE) {
    i2s_zero_dma_buffer((i2s_port_t)I2S_SPEAKER_PORT);
    xSemaphoreGive(s_pcmOutputMutex);
  }
}

void AudioManager::pause() {
  if (s_mutex) xSemaphoreTake(s_mutex, portMAX_DELAY);
  if (s_state != PlaybackState::PLAYING) {
    if (s_mutex) xSemaphoreGive(s_mutex);
    return;
  }
  s_state = PlaybackState::PAUSED;
  if (s_mutex) xSemaphoreGive(s_mutex);
  LOG_I(LOG_TAG_AUDIO, "Pause");
}

void AudioManager::resume() {
  if (s_mutex) xSemaphoreTake(s_mutex, portMAX_DELAY);
  if (s_state != PlaybackState::PAUSED) {
    if (s_mutex) xSemaphoreGive(s_mutex);
    return;
  }
  s_state = PlaybackState::PLAYING;
  if (s_mutex) xSemaphoreGive(s_mutex);
  LOG_I(LOG_TAG_AUDIO, "Resume");
}

bool AudioManager::next() {
  if (s_mutex) xSemaphoreTake(s_mutex, portMAX_DELAY);
  if (s_playlist.empty()) {
    if (s_mutex) xSemaphoreGive(s_mutex);
    return false;
  }

  s_currentTrack++;
  if (s_currentTrack >= (int)s_playlist.size()) {
    if (s_mode == PlaybackMode::REPEAT) {
      s_currentTrack = 0;
    } else if (s_mode == PlaybackMode::RANDOM) {
      s_currentTrack = random(0, s_playlist.size());
    } else {
      s_currentTrack = s_playlist.size() - 1;
      if (s_mutex) xSemaphoreGive(s_mutex);
      return false;
    }
  }

  s_currentFile = s_playlist[s_currentTrack];
  s_state = PlaybackState::PLAYING;
  resetPlaybackProgress();
  if (s_mutex) xSemaphoreGive(s_mutex);

  LOG_I(LOG_TAG_AUDIO, "Next track: %d (%s)", s_currentTrack, s_currentFile.c_str());
  EventBus::publish(EventTopic::TrackChanged);
  return true;
}

bool AudioManager::prev() {
  if (s_mutex) xSemaphoreTake(s_mutex, portMAX_DELAY);
  if (s_playlist.empty()) {
    if (s_mutex) xSemaphoreGive(s_mutex);
    return false;
  }

  s_currentTrack--;
  if (s_currentTrack < 0) {
    if (s_mode == PlaybackMode::REPEAT || s_mode == PlaybackMode::RANDOM) {
      s_currentTrack = s_playlist.size() - 1;
    } else {
      s_currentTrack = 0;
      if (s_mutex) xSemaphoreGive(s_mutex);
      return false;
    }
  }

  s_currentFile = s_playlist[s_currentTrack];
  s_state = PlaybackState::PLAYING;
  resetPlaybackProgress();
  if (s_mutex) xSemaphoreGive(s_mutex);

  LOG_I(LOG_TAG_AUDIO, "Prev track: %d (%s)", s_currentTrack, s_currentFile.c_str());
  EventBus::publish(EventTopic::TrackChanged);
  return true;
}

void AudioManager::setVolume(int volume) {
  s_volume = constrain(volume, 0, 21);
  LOG_I(LOG_TAG_AUDIO, "Volume: %d", s_volume);
}

int AudioManager::getVolume() {
  return s_volume;
}

void AudioManager::setMode(PlaybackMode mode) {
  s_mode = mode;
  LOG_I(LOG_TAG_AUDIO, "Mode: %d", (int)mode);
}

PlaybackMode AudioManager::getMode() {
  return s_mode;
}

bool AudioManager::isRunning() {
  return s_state == PlaybackState::PLAYING || s_pcmStreamActive;
}

uint32_t AudioManager::getPcmStreamGeneration() {
  return s_pcmStreamGeneration;
}

bool AudioManager::isPcmStreamActive() {
  return s_pcmStreamActive;
}

bool AudioManager::isPaused() {
  return s_state == PlaybackState::PAUSED;
}

int AudioManager::getPlaybackProgress() {
  return (int)s_playbackProgress;
}

uint32_t AudioManager::getPlaybackPositionMs() {
  return s_positionMs;
}

uint32_t AudioManager::getPlaybackDurationMs() {
  return s_durationMs;
}

PlaybackState AudioManager::getState() {
  return s_state;
}

bool AudioManager::wasLastPlaybackSuccessful() {
  return s_lastPlaybackSucceeded;
}

String AudioManager::getCurrentFile() {
  return s_currentFile;
}

int AudioManager::getCurrentTrackIndex() {
  return s_currentTrack;
}

int AudioManager::getPlaylistSize() {
  return s_playlist.size();
}

void AudioManager::playConnectionChime() {
  // The playback task owns all speaker writes. Queueing here keeps heartbeat
  // and display work non-blocking and cannot contend with active media output.
  if (s_i2sInitialized) s_connectionChimePending = true;
}

void AudioManager::cancelConnectionChime() {
  s_connectionChimePending = false;
}

void AudioManager::playListeningChime() {
  // A BOOT press always takes priority over a queued dashboard preview. The
  // preview must never delay the listening cue or fire into the mic recording
  // right after it (the audio task is idle between the cue and capture start).
  // A preview already playing is stopped by the BOOT handler's stop() call.
  s_testSoundPending = false;
  if (s_i2sInitialized) s_listeningChimePending = true;
}

void AudioManager::playVoicePrompt(VoicePrompt prompt, const String &otp) {
  // Onboarding prompts queue like the other cues and only run while media is
  // idle, so they can never interrupt user content. They are deliberately
  // lower priority than the listening cue: a BOOT press cancels a queued
  // prompt (a fresh-flash device has no media to play anyway).
  s_setupPromptPending = false;
  s_connectedPromptPending = false;
  s_voicePromptCancelled = true;  // abort any announcement already playing
  switch (prompt) {
    case VoicePrompt::SETUP:
      if (s_i2sInitialized) s_setupPromptPending = true;
      break;
    case VoicePrompt::CONNECTED:
      // Capture the digits at queue time so the spoken code always matches
      // what was on screen when the announcement was requested.
      {
        size_t n = 0;
        for (; n < otp.length() && n < sizeof(s_otpDigits) - 1; n++) {
          s_otpDigits[n] = otp[n];
        }
        s_otpDigits[n] = '\0';
      }
      if (s_i2sInitialized) s_connectedPromptPending = true;
      break;
    case VoicePrompt::NONE:
    default:
      break;
  }
}

void AudioManager::cancelVoicePrompt() {
  s_setupPromptPending = false;
  s_connectedPromptPending = false;
  // Abort a multi-clip announcement that is already in flight.
  s_voicePromptCancelled = true;
}

void AudioManager::playTestSound() {
  // Queued on the audio task like the chimes; only runs while idle so it can
  // never interrupt media playback. The preview MP3 is played through the
  // standard decoder at the current s_volume (applied in writePcm), so the
  // parent hears the preview at the selected volume.
  if (s_i2sInitialized) s_testSoundPending = true;
}

// ─── AI reminder alert ──────────────────────────────────────────────────────
// Preferred alert audio: the chime synced by the backend heartbeat into the
// Reminders category (or the spoken AI-tts file when reminderVoiceMode
// is "spoken").

String AudioManager::s_reminderAlertFile = "";
bool AudioManager::s_reminderAlertOneTime = false;

void AudioManager::startReminderAlert(const String &spokenPath,
                                      bool oneTimeSchedule) {
  if (!s_i2sInitialized) {
    LOG_W(LOG_TAG_AUDIO, "Reminder alert not started: I²S not initialized");
    return;
  }
  s_reminderAlertActive = true;
  // Spoken mode: loop the caller-supplied AI-speech file (or fall back to the
  // chime when it failed to materialize). Empty arg = classic chime alert.
  s_reminderAlertFile = spokenPath;
  s_reminderAlertOneTime = oneTimeSchedule && s_reminderAlertFile.length() > 0;
  if (s_reminderAlertFile.length() > 0 &&
      !(SDManager::isMounted() &&
        SD_MMC.exists(SDManager::normalizePath(s_reminderAlertFile)))) {
    LOG_W(LOG_TAG_AUDIO, "Reminder spoken file missing ('%s') — falling back to chime",
      s_reminderAlertFile.c_str());
    s_reminderAlertFile = "";
  }
  LOG_I(LOG_TAG_AUDIO, "Reminder alert STARTED (mode=%s, repeats until BOOT)",
    s_reminderAlertFile.length() > 0 ? "spoken" : "chime");
  // Diagnostic: what the first pass will try to resolve, so a silent alert
  // (chime not synced yet / no Reminders file / SD unmounted) is visible in
  // one glance. Computed values are logged per pass in playReminderAlertPassIfIdle().
  LOG_I(LOG_TAG_AUDIO, "Reminder alert: SD mounted=%d, chime='%s' exists=%d, spoken='%s'",
    (int)SDManager::isMounted(), kPreferredReminderChime,
    (int)(SDManager::isMounted() &&
          SD_MMC.exists(SDManager::normalizePath(kPreferredReminderChime))),
    s_reminderAlertFile.c_str());
}

void AudioManager::stopReminderAlert() {
  if (!s_reminderAlertActive) return;
  s_reminderAlertActive = false;
  // One-time reminders: the spoken TTS scratch file is single-use. Delete it
  // after the pipeline is stopped (the BOOT handler calls AudioManager::stop()
  // first, and each playback pass completes inside this function's caller,
  // so a file reaching this point is no longer being decoded). Delete errors
  // are logged, never fatal — a stuck file is cleaned on the next boot sweep.
  if (s_reminderAlertOneTime && s_reminderAlertFile.length() > 0) {
    String path = s_reminderAlertFile;
    if (SDManager::isMounted() && SDManager::exists(path)) {
      if (SDManager::remove(path)) {
        LOG_I(LOG_TAG_AUDIO, "Reminder alert: deleted one-time spoken file '%s'", path.c_str());
      } else {
        LOG_E(LOG_TAG_AUDIO, "Reminder alert: FAILED to delete one-time spoken file '%s'", path.c_str());
      }
    }
  }
  s_reminderAlertFile = "";  // drop the spoken file with the alert
  s_reminderAlertOneTime = false;
  LOG_I(LOG_TAG_AUDIO, "Reminder alert acknowledged — stopped");
}

bool AudioManager::isReminderAlertActive() {
  return s_reminderAlertActive;
}

void AudioManager::playReminderAlertPassIfIdle() {
  if (!s_reminderAlertActive) return;
  if (!s_i2sInitialized) return;
  if (s_state != PlaybackState::STOPPED) return;

  // Gap between buzzes so consecutive passes have a clear separation.
  static unsigned long lastPassEndMs = 0;
  if (lastPassEndMs != 0 && millis() - lastPassEndMs < 700) return;

  // Diagnostic: why a pass did not even run (other audio owns the pipeline,
  // or the card dropped). Repeated only every 10 s to avoid log spam while
  // real playback continues over an active alert.
  static unsigned long lastSkipLogMs = 0;
  unsigned long nowMs = millis();
  if (s_state != PlaybackState::STOPPED || !SDManager::isMounted()) {
    if (nowMs - lastSkipLogMs >= 10000UL) {
      lastSkipLogMs = nowMs;
      LOG_W(LOG_TAG_AUDIO, "Reminder alert pass skipped: state=%d sdMounted=%d",
        (int)s_state, (int)SDManager::isMounted());
    }
    return;
  }

  // Resolve the alert audio: spoken mode (AI reminder voice) first, then the
  // built-in "AI Reminder" chime synced by the backend heartbeat, then any
  // file in the Reminders category. Last resort: the embedded test-sound MP3,
  // so a fresh device is never silent before its chime download lands.
  static String alertPath;
  if (s_reminderAlertFile.length() > 0) {
    alertPath = s_reminderAlertFile;
  } else if (!SD_MMC.exists(SDManager::normalizePath(kPreferredReminderChime))) {
    LOG_I(LOG_TAG_AUDIO, "Reminder alert: preferred chime missing — scanning /sdcard/Reminders");
    alertPath = "";
    String remindersDir = SDManager::normalizePath("/sdcard/Reminders");
    File dir = SD_MMC.open(remindersDir);
    if (!dir || !dir.isDirectory()) {
      LOG_W(LOG_TAG_AUDIO, "Reminder alert: cannot open Reminders dir on SD card");
    } else {
      File entry = dir.openNextFile();
      while (entry) {
        if (!entry.isDirectory()) {
          String name = entry.name();
          entry.close();
          int slash = name.lastIndexOf('/');
          if (slash >= 0) name = name.substring(slash + 1);
          if (name.endsWith(".mp3") || name.endsWith(".wav")) {
            alertPath = String("/sdcard/Reminders/") + name;
            break;
          }
        }
        entry.close();
      }
    }
    if (dir) dir.close();
    if (alertPath.isEmpty()) {
      // Fresh device whose chime download hasn't landed yet: fall back to the
      // embedded test-sound MP3 (same asset the dashboard preview plays, via
      // the same ensureEmbeddedMp3File mechanism). The alert stays audible —
      // and once the backend chime syncs, it takes precedence automatically.
      LOG_W(LOG_TAG_AUDIO, "Reminder alert: no audio in /sdcard/Reminders — falling back to embedded test sound");
      if (!ensureTestSoundFile()) {
        // SD not mounted / materialization failed — keep the alert state
        // (BOOT still dismisses it) and avoid a hot loop by treating this
        // moment as a finished pass.
        LOG_E(LOG_TAG_AUDIO, "Reminder alert: embedded test sound materialization FAILED (sd mount/unavailable)");
        lastPassEndMs = millis();
        return;
      }
      alertPath = kTestSoundSdPath;
    }
  } else {
    alertPath = kPreferredReminderChime;
  }
  LOG_I(LOG_TAG_AUDIO, "Reminder alert: playing pass from '%s'", alertPath.c_str());

  // Adopt PLAYING for the duration of one chime pass (same pattern as the
  // other embedded prompts): no playback events are published, so the display
  // never leaves its screen and the heartbeat never reports the alert as
  // "now playing". playMp3File()/playWavFile() decode only while PLAYING.
  if (s_mutex) xSemaphoreTake(s_mutex, portMAX_DELAY);
  String priorFile = s_currentFile;
  s_state = PlaybackState::PLAYING;
  if (s_mutex) xSemaphoreGive(s_mutex);

  if (alertPath.endsWith(".wav")) {
    playWavFile(alertPath);
  } else {
    playMp3File(alertPath);
  }

  // Restore idle unless a real playback request took over mid-pass (it
  // would have armed a different file and set PLAYING — leave it alone).
  if (s_mutex) xSemaphoreTake(s_mutex, portMAX_DELAY);
  if (s_state == PlaybackState::PLAYING && s_currentFile == priorFile) {
    s_state = PlaybackState::STOPPED;
  }
  if (s_mutex) xSemaphoreGive(s_mutex);

  lastPassEndMs = millis();
  LOG_I(LOG_TAG_AUDIO, "Reminder alert pass complete (state=%d, alertActive=%d)",
    (int)s_state, (int)s_reminderAlertActive);
}

void AudioManager::playConnectionChimeNow() {
  if (!s_i2sInitialized || s_state != PlaybackState::STOPPED) return;

  // Use the default I²S sample rate (44100 Hz, set in begin()) to avoid an
  // i2s_driver_uninstall + i2s_driver_install cycle. On ESP32-S3 the GPIO
  // matrix register writes during that cycle can corrupt the BOOT button
  // (GPIO 0, strapping-pin group), making it unresponsive until reboot.
  static int16_t tone[882];
  const int sampleRate = 44100;
  const size_t toneSamples = 882;  // 20 ms @ 44100 Hz
  const int notes[] = { 660, 880 };
  for (int note = 0; note < 2; ++note) {
    for (size_t i = 0; i < toneSamples; ++i) {
      float envelope = 1.0f - ((float)i / (float)toneSamples);
      tone[i] = (int16_t)(sinf(2.0f * PI * notes[note] * i / sampleRate) *
                          3500.0f * envelope);
    }
    writePcm(tone, toneSamples, sampleRate);
    vTaskDelay(pdMS_TO_TICKS(35));
  }
}

void AudioManager::playListeningChimeNow() {
  if (!s_i2sInitialized || s_state != PlaybackState::STOPPED) return;

  // Use the default I²S sample rate (44100 Hz) — same reasoning as the
  // connection chime: avoids the GPIO matrix corruption on GPIO 0 that
  // occurs when i2s_driver_uninstall + install is called.
  static int16_t tone[661];
  const int sampleRate = 44100;
  const size_t toneSamples = 661;  // ~15 ms @ 44100 Hz
  for (size_t i = 0; i < toneSamples; ++i) {
    float envelope = 1.0f - ((float)i / (float)toneSamples);
    tone[i] = (int16_t)(sinf(2.0f * PI * 1040.0f * i / sampleRate) *
                        3000.0f * envelope);
  }
  writePcm(tone, toneSamples, sampleRate);
}

bool AudioManager::ensureEmbeddedMp3File(const char *sdPath,
                                         const unsigned char *data,
                                         uint32_t size) {
  if (!SDManager::isMounted()) {
    LOG_W(LOG_TAG_AUDIO, "Embedded MP3: SD card not mounted");
    return false;
  }

  // Reuse an existing intact copy so the SD card is only written once.
  if (SDManager::exists(sdPath)) {
    File f = SDManager::open(sdPath, "r");
    bool ok = f && f.size() == size;
    if (f) f.close();
    if (ok) return true;
    // Stale/corrupt copy — rewrite below.
    SDManager::remove(sdPath);
  }

  // Ensure the containing folder exists (e.g. /sdcard/system).
  String dir = sdPath;
  int slash = dir.lastIndexOf('/');
  if (slash > 0) {
    dir = dir.substring(0, slash);
    if (!SDManager::exists(dir) && !SDManager::mkdir(dir)) {
      LOG_E(LOG_TAG_AUDIO, "Embedded MP3: cannot create folder %s", dir.c_str());
      return false;
    }
  }

  File file = SDManager::open(sdPath, "w");
  if (!file) {
    LOG_E(LOG_TAG_AUDIO, "Embedded MP3: cannot create %s", sdPath);
    return false;
  }
  size_t written = file.write(data, size);
  file.close();

  if (written != size) {
    LOG_E(LOG_TAG_AUDIO, "Embedded MP3: short write (%u/%u bytes) for %s",
          (unsigned)written, (unsigned)size, sdPath);
    SDManager::remove(sdPath);
    return false;
  }

  LOG_I(LOG_TAG_AUDIO, "Embedded MP3 materialized: %s (%u bytes)",
        sdPath, (unsigned)written);
  return true;
}

bool AudioManager::ensureTestSoundFile() {
  return ensureEmbeddedMp3File(kTestSoundSdPath, TEST_SOUND_MP3_DATA,
                               TEST_SOUND_MP3_SIZE);
}

// Shared body of the voice-prompt playback: adopt PLAYING for the duration
// of the prompt (no playback events are published, so the display never
// leaves its current screen and the heartbeat never reports the prompt as
// "now playing"), decode, then restore STOPPED unless a real playback
// request (voice, schedule, MQTT) took over the pipeline meanwhile.
void AudioManager::playEmbeddedPrompt(const char *sdPath) {
  if (s_mutex) xSemaphoreTake(s_mutex, portMAX_DELAY);
  String priorFile = s_currentFile;
  s_state = PlaybackState::PLAYING;
  if (s_mutex) xSemaphoreGive(s_mutex);

  playMp3File(sdPath);

  if (s_mutex) xSemaphoreTake(s_mutex, portMAX_DELAY);
  if (s_state == PlaybackState::PLAYING && s_currentFile == priorFile) {
    s_state = PlaybackState::STOPPED;
  }
  if (s_mutex) xSemaphoreGive(s_mutex);
}

bool AudioManager::playPromptClip(const char *sdPath,
                                  const unsigned char *data,
                                  uint32_t size) {
  // Same reasoning as the chimes: keep the default I²S config and let the
  // decoder reconfigure per file — avoids the GPIO-matrix corruption on the
  // BOOT strapping pin (GPIO 0) from an install/uninstall cycle.
  if (!ensureEmbeddedMp3File(sdPath, data, size)) {
    LOG_W(LOG_TAG_AUDIO, "Prompt clip skipped: materialization failed (%s)",
          sdPath);
    return false;
  }

  playEmbeddedPrompt(sdPath);
  return true;
}

void AudioManager::playOtpAnnouncementNow() {
  if (!s_i2sInitialized || s_state != PlaybackState::STOPPED) return;

  s_voicePromptCancelled = false;

  // 1. "Great! I am connected now" — the connectivity announcement leads
  //    straight into the code so it plays as one sentence.
  playPromptClip(kConnectedPromptSdPath, VOICE_PROMPT_CONNECTED_MP3_DATA,
                 VOICE_PROMPT_CONNECTED_MP3_SIZE);
  if (s_voicePromptCancelled) return;
  vTaskDelay(pdMS_TO_TICKS(350));

  // 2. "Your OTP is <digits>" — each digit spoken individually with a short
  //    pause so the parent can note the code down while listening.
  playPromptClip(kOtpIntroSdPath, OTP_PROMPT_INTRO_MP3_DATA,
                 OTP_PROMPT_INTRO_MP3_SIZE);
  vTaskDelay(pdMS_TO_TICKS(300));
  for (const char *p = (const char *)s_otpDigits; *p != '\0'; ++p) {
    if (s_voicePromptCancelled) break;  // BOOT press / Wi-Fi drop — stop now
    if (*p < '0' || *p > '9') continue;  // skip anything non-digit
    // Never steal the pipeline back if real media started mid-announcement.
    if (s_state != PlaybackState::STOPPED) {
      LOG_I(LOG_TAG_AUDIO, "OTP announcement: media took over — aborting");
      return;
    }
    const OtpDigitClip &clip = kOtpDigitClips[*p - '0'];
    playPromptClip(kOtpDigitSdPath, clip.data, clip.size);
    // Short pause between digits so they stay clearly separated.
    vTaskDelay(pdMS_TO_TICKS(450));
  }
  if (s_voicePromptCancelled) return;

  // 3. "Enter this code in your app to pair me".
  if (s_state != PlaybackState::STOPPED) return;  // media took over
  vTaskDelay(pdMS_TO_TICKS(250));
  playPromptClip(kOtpOutroSdPath, OTP_PROMPT_OUTRO_MP3_DATA,
                 OTP_PROMPT_OUTRO_MP3_SIZE);

  LOG_I(LOG_TAG_AUDIO, "OTP announcement done (code=%s)",
        (const char *)s_otpDigits);
}

void AudioManager::playSetupPromptNow() {
  if (!s_i2sInitialized || s_state != PlaybackState::STOPPED) return;
  s_voicePromptCancelled = false;
  playPromptClip(kSetupPromptSdPath, VOICE_PROMPT_SETUP_MP3_DATA,
                 VOICE_PROMPT_SETUP_MP3_SIZE);
}

void AudioManager::playTestSoundNow() {
  if (!s_i2sInitialized || s_state != PlaybackState::STOPPED) return;

  // The dashboard preview is a real MP3 played through the same decoder as
  // normal media, so the parent hears exactly what their volume setting will
  // produce. The embedded bytes are materialized to the SD card on first use.
  if (!ensureTestSoundFile()) {
    LOG_W(LOG_TAG_AUDIO, "Test sound skipped: preview MP3 unavailable");
    return;
  }

  // playMp3File() decodes only while s_state == PLAYING, so adopt PLAYING for
  // the duration of the preview. No playback events are published, so the
  // display never leaves its current screen and the heartbeat never reports
  // the preview as "now playing".
  String priorFile;
  if (s_mutex) xSemaphoreTake(s_mutex, portMAX_DELAY);
  priorFile = s_currentFile;
  s_state = PlaybackState::PLAYING;
  if (s_mutex) xSemaphoreGive(s_mutex);

  playMp3File(kTestSoundSdPath);

  // Return to idle unless a real playback request (voice, schedule, MQTT)
  // took over the pipeline while the preview was playing — in that case the
  // new file is already armed and the task loop will pick it up.
  if (s_mutex) xSemaphoreTake(s_mutex, portMAX_DELAY);
  if (s_state == PlaybackState::PLAYING && s_currentFile == priorFile) {
    s_state = PlaybackState::STOPPED;
  }
  if (s_mutex) xSemaphoreGive(s_mutex);
}

void AudioManager::resetPlaybackProgress() {
  s_positionMs = 0;
  s_durationMs = 0;
  s_playbackProgress = 0;
}

void AudioManager::updatePlaybackProgress(uint32_t positionMs,
                                          uint32_t durationMs,
                                          bool complete) {
  s_positionMs = positionMs;
  s_durationMs = durationMs;
  if (complete) {
    s_playbackProgress = 100;
    return;
  }

  uint32_t percent = durationMs > 0
    ? (uint32_t)(((uint64_t)positionMs * 100ULL) / durationMs)
    : 0;
  // Reserve 100% for confirmed natural completion of the decoder loop.
  s_playbackProgress = (uint8_t)min((uint32_t)99, percent);
}

// ─── Task ─────────────────────────────────────────────────────────────────────

void AudioManager::startTask() {
  xTaskCreatePinnedToCore(
    taskLoop,
    "audio_playback",
    TASK_AUDIO_STACK,
    nullptr,
    TASK_AUDIO_PRIORITY,
    &s_taskHandle,
    TASK_AUDIO_CORE
  );
  LOG_I(LOG_TAG_AUDIO, "Playback task started (stack=%d, core=%d)",
    TASK_AUDIO_STACK, TASK_AUDIO_CORE);
}

void AudioManager::taskLoop(void *params) {
  while (true) {
    // Snapshot shared state under the mutex to avoid racing with Core 0
    // (playFile/playPlaylist/stop/next/prev modify these from the main loop).
    if (s_mutex) xSemaphoreTake(s_mutex, portMAX_DELAY);
    PlaybackState state = s_state;
    String path = s_currentFile;
    if (s_mutex) xSemaphoreGive(s_mutex);

    if (state == PlaybackState::PLAYING && path.length() > 0) {
      // Claim decoder ownership atomically with respect to beginPcmStream().
      // The direct stream holds this mutex for its reservation lifetime.
      if (xSemaphoreTake(s_pcmOutputMutex, 0) != pdTRUE) {
        vTaskDelay(pdMS_TO_TICKS(10));
        continue;
      }
      if (s_pcmStreamActive) {
        xSemaphoreGive(s_pcmOutputMutex);
        vTaskDelay(pdMS_TO_TICKS(10));
        continue;
      }
      if (s_state != PlaybackState::PLAYING || s_currentFile != path) {
        xSemaphoreGive(s_pcmOutputMutex);
        continue;
      }
      if (s_lastPlaybackSucceeded) s_lastPlaybackSucceeded = false;
      s_decoderActive = true;
      xSemaphoreGive(s_pcmOutputMutex);
      String lower = path;
      lower.toLowerCase();
      const uint32_t streamGeneration = s_pcmStreamGeneration;
      bool decodeComplete = false;
      if (lower.endsWith(".mp3")) {
        decodeComplete = playMp3File(path);
      } else if (lower.endsWith(".wav")) {
        decodeComplete = playWavFile(path);
      } else {
        LOG_E(LOG_TAG_AUDIO, "Unsupported format: %s", path.c_str());
        if (s_mutex) xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_state = PlaybackState::STOPPED;
        if (s_mutex) xSemaphoreGive(s_mutex);
      }

      // A successful decoder means every sample was handed to DMA, not that
      // the final descriptor has reached the amplifier yet. Keep the playback
      // state active until that tail drains so the conversation FSM cannot
      // return home (or accept another listening turn) while audio is audible.
      if (decodeComplete && s_state == PlaybackState::PLAYING && s_currentSampleRate > 0 &&
          !waitForPcmDrain(s_currentSampleRate)) {
        decodeComplete = false;
        LOG_E(LOG_TAG_AUDIO, "Playback DMA drain failed: %s", path.c_str());
      }

      // Release decoder ownership only after the final write and optional DMA
      // drain have returned. stop() changes s_state before taking this lock,
      // so any final sample submitted after stop is silenced here.
      if (xSemaphoreTake(s_pcmOutputMutex, portMAX_DELAY) == pdTRUE) {
        s_decoderActive = false;
        if (s_state == PlaybackState::STOPPED && s_i2sInitialized) {
          i2s_zero_dma_buffer((i2s_port_t)I2S_SPEAKER_PORT);
        }
        xSemaphoreGive(s_pcmOutputMutex);
      }
      if (streamGeneration != s_pcmStreamGeneration) {
        if (s_mutex) xSemaphoreTake(s_mutex, portMAX_DELAY);
        if (s_currentFile == path) s_state = PlaybackState::STOPPED;
        if (s_mutex) xSemaphoreGive(s_mutex);
        continue;
      }

      // Track ended — handle next based on mode
      if (s_mutex) xSemaphoreTake(s_mutex, portMAX_DELAY);
      PlaybackState postState = s_state;
      PlaybackMode mode = s_mode;
      if (s_mutex) xSemaphoreGive(s_mutex);

      if (postState == PlaybackState::PLAYING && decodeComplete) {
        // File finished naturally. Only now may the UI show 100%.
        updatePlaybackProgress(s_durationMs, s_durationMs, true);
        s_lastPlaybackSucceeded = true;
        if (mode == PlaybackMode::LOOP) {
          // Replay same file with a fresh track-local progress timeline.
          resetPlaybackProgress();
          continue;
        } else if (mode == PlaybackMode::SINGLE) {
          if (s_mutex) xSemaphoreTake(s_mutex, portMAX_DELAY);
          s_state = PlaybackState::STOPPED;
          if (s_mutex) xSemaphoreGive(s_mutex);
          EventBus::publish(EventTopic::PlaybackEnded);
        } else {
          // Playlist mode — try next
          if (!next()) {
            if (s_mutex) xSemaphoreTake(s_mutex, portMAX_DELAY);
            s_state = PlaybackState::STOPPED;
            if (s_mutex) xSemaphoreGive(s_mutex);
            EventBus::publish(EventTopic::PlaybackEnded);
          }
        }
      } else if (postState == PlaybackState::STOPPED || !decodeComplete) {
        s_lastPlaybackSucceeded = false;
        updatePlaybackProgress(s_positionMs, s_durationMs, false);
        if (postState == PlaybackState::PLAYING) {
          if (s_mutex) xSemaphoreTake(s_mutex, portMAX_DELAY);
          // Do not overwrite a newer file request that took ownership while
          // the current decoder was closing its source.
          if (s_currentFile == path) s_state = PlaybackState::STOPPED;
          if (s_mutex) xSemaphoreGive(s_mutex);
        }
        LOG_E(LOG_TAG_AUDIO, "Playback failed/incomplete: %s", path.c_str());
        EventBus::publish(EventTopic::PlaybackEnded);
      }
    } else {
      // Speaker cues are serialized on the audio task and only run while idle.
      // A user BOOT press takes priority over a queued connectivity cue.
      if (s_listeningChimePending && state == PlaybackState::STOPPED) {
        s_listeningChimePending = false;
        playListeningChimeNow();
      } else if (s_testSoundPending && state == PlaybackState::STOPPED) {
        // Dashboard "Test Sound" preview — plays only while idle so it can
        // never interrupt or glitch media playback.
        s_testSoundPending = false;
        playTestSoundNow();
      } else if (s_connectionChimePending && state == PlaybackState::STOPPED) {
        s_connectionChimePending = false;
        playConnectionChimeNow();
      } else if (s_setupPromptPending && state == PlaybackState::STOPPED) {
        // First-boot onboarding voice prompt ("please connect me to Wi-Fi").
        s_setupPromptPending = false;
        playSetupPromptNow();
      } else if (s_connectedPromptPending && state == PlaybackState::STOPPED) {
        // Onboarding announcement after internet comes up while unpaired:
        // connectivity line, the OTP digits one by one, then the pairing
        // instruction.
        s_connectedPromptPending = false;
        playOtpAnnouncementNow();
      } else {
        // AI reminder alert: while active, buzz again whenever the pipeline
        // is idle. Runs after all one-shot cues so a queued chime/OTP
        // announcement still completes first; cleared only by
        // AudioManager::stopReminderAlert() (BOOT acknowledge).
        playReminderAlertPassIfIdle();
        vTaskDelay(pdMS_TO_TICKS(100));
      }
    }
  }
}

// ─── MP3 decode ───────────────────────────────────────────────────────────────
// Uses a sliding input buffer (memmove) matching the 01_mp3_player reference.
// The previous implementation read a full buffer each iteration and decoded
// with an offset, but discarded leftover bytes at the buffer boundary — this
// lost frames that spanned the 2 KB boundary and caused audible glitches.
// Stereo is downmixed to mono using the LEFT channel only (matching the
// reference); averaging L+R can cause phase cancellation and is not what the
// reference does.

bool AudioManager::playMp3File(const String &path) {
  File file = SD_MMC.open(SDManager::normalizePath(path), "r");
  if (!file) {
    LOG_E(LOG_TAG_AUDIO, "Cannot open: %s", path.c_str());
    return false;
  }

  LOG_D(LOG_TAG_AUDIO, "Decoding MP3: %s (%u bytes)", path.c_str(), (unsigned)file.size());

  mp3dec_init(&s_mp3dec);
  mp3dec_frame_info_t frameInfo;
  bool firstFrame = true;

  int bufLen = 0;       // valid bytes currently in s_mp3Buf
  int bufPos = 0;       // read cursor into s_mp3Buf
  uint32_t totalFileBytes = file.size();
  uint32_t fileBytesRead = 0;
  uint64_t decodedSamples = 0;
  uint32_t durationEstimateMs = 0;
  uint32_t lastProgressMs = 0;
  uint32_t lastSampleRate = 0;

  while (s_state == PlaybackState::PLAYING) {
    // Refill the sliding buffer when the remaining data is low.
    if (bufLen - bufPos < 1024) {
      int remaining = bufLen - bufPos;
      if (remaining > 0 && bufPos > 0) {
        memmove(s_mp3Buf, s_mp3Buf + bufPos, remaining);
      }
      bufPos = 0;
      bufLen = remaining;

      int space = (int)sizeof(s_mp3Buf) - bufLen;
      if (space > 0 && fileBytesRead < totalFileBytes) {
        int toRead = (space > (int)(totalFileBytes - fileBytesRead))
          ? (int)(totalFileBytes - fileBytesRead) : space;
        int bytesRead = file.read(s_mp3Buf + bufLen, toRead);
        if (bytesRead > 0) {
          bufLen += bytesRead;
          fileBytesRead += bytesRead;
        }
      }
    }

    // No more data to decode.
    if (bufLen - bufPos <= 0) break;

    int samples = mp3dec_decode_frame(
      &s_mp3dec,
      s_mp3Buf + bufPos,
      bufLen - bufPos,
      s_pcmBuf,
      &frameInfo
    );

    // Advance past the consumed frame.
    if (frameInfo.frame_bytes > 0) {
      bufPos += frameInfo.frame_bytes;
    } else {
      // Could not find a frame sync — skip one byte to resync.
      bufPos++;
    }

    if (samples == 0) continue;

    // Downmix to mono. The reference uses the LEFT channel only
    // (pcmBuf[i * 2]); averaging L+R can cause phase cancellation.
    int16_t *out = s_pcmBuf;
    if (frameInfo.channels == 2) {
      for (int i = 0; i < samples; i++) {
        s_monoBuf[i] = s_pcmBuf[i * 2];
      }
      out = s_monoBuf;
    }

    if (firstFrame) {
      LOG_D(LOG_TAG_AUDIO, "MP3: %d Hz, %d ch, %d kbps, %d samples/frame",
        frameInfo.hz, frameInfo.channels, frameInfo.bitrate_kbps, samples);
      if (frameInfo.bitrate_kbps > 0) {
        // Convert bytes to milliseconds: (bytes * 8 bits/byte * 1000 ms/s)
        // divided by (kbps * 1000 bits/s), so the 1000 factors cancel.
        durationEstimateMs = (uint32_t)(((uint64_t)totalFileBytes * 8ULL) /
                                        (uint32_t)frameInfo.bitrate_kbps);
      }
      lastSampleRate = frameInfo.hz;
      firstFrame = false;
    }

    writePcm(out, samples, frameInfo.hz);
    decodedSamples += (uint32_t)samples;
    if (frameInfo.hz > 0) lastSampleRate = frameInfo.hz;
    uint32_t positionMs = lastSampleRate > 0
      ? (uint32_t)((decodedSamples * 1000ULL) / lastSampleRate)
      : 0;
    if (positionMs - lastProgressMs >= 100) {
      // Decoder sample time is authoritative. Duration is derived from the MP3
      // stream bitrate and refined by the actual decoded endpoint below.
      updatePlaybackProgress(positionMs, durationEstimateMs);
      lastProgressMs = positionMs;
    }

    // Handle pause.
    while (s_state == PlaybackState::PAUSED) {
      vTaskDelay(pdMS_TO_TICKS(50));
    }
  }

  if (s_state == PlaybackState::PLAYING) {
    uint32_t actualMs = lastSampleRate > 0
      ? (uint32_t)((decodedSamples * 1000ULL) / lastSampleRate)
      : lastProgressMs;
    // Use the bitrate estimate for the display timeline while decoding, but
    // clamp the final duration to the actual decoded endpoint so the bar does
    // not jump backward or reach 100% early.
    uint32_t finalDurationMs = durationEstimateMs > actualMs
      ? durationEstimateMs : actualMs;
    // Reserve 100% for taskLoop after the final DMA descriptors have drained.
    updatePlaybackProgress(actualMs, finalDurationMs, false);
  }
  file.close();
  LOG_D(LOG_TAG_AUDIO, "MP3 decode complete: %s", path.c_str());
  return true;
}

// ─── WAV playback ─────────────────────────────────────────────────────────────
// Matches the 01_mp3_player reference: parses the WAV header properly (RIFF/
// WAVE/fmt/data chunks), supports 8-bit and 16-bit, mono and stereo, and
// downmixes stereo to mono using the LEFT channel only. The previous
// implementation assumed a fixed 44-byte header (breaks on files with extra
// chunks), cast raw bytes to int16_t without handling 8-bit or stereo, and
// passed stereo data directly to a mono I²S channel (causing distortion).

bool AudioManager::playWavFile(const String &path) {
  File file = SD_MMC.open(SDManager::normalizePath(path), "r");
  if (!file) {
    LOG_E(LOG_TAG_AUDIO, "Cannot open: %s", path.c_str());
    return false;
  }

  const uint32_t fileSize = file.size();
  if (fileSize < 44) {
    LOG_E(LOG_TAG_AUDIO, "WAV too small: %s", path.c_str());
    file.close();
    return false;
  }

  // ── Parse RIFF / WAVE header ──────────────────────────────────────────────
  uint8_t tag[4];
  if (file.read(tag, 4) != 4 || memcmp(tag, "RIFF", 4) != 0) {
    LOG_E(LOG_TAG_AUDIO, "WAV: not RIFF");
    file.close();
    return false;
  }
  file.seek(file.position() + 4);  // skip fileSize
  if (file.read(tag, 4) != 4 || memcmp(tag, "WAVE", 4) != 0) {
    LOG_E(LOG_TAG_AUDIO, "WAV: not WAVE");
    file.close();
    return false;
  }

  // ── Parse fmt chunk ────────────────────────────────────────────────────────
  if (file.read(tag, 4) != 4 || memcmp(tag, "fmt ", 4) != 0) {
    LOG_E(LOG_TAG_AUDIO, "WAV: fmt chunk not found");
    file.close();
    return false;
  }

  uint32_t fmtChunkSize;
  uint16_t audioFormat, numChannels, bitsPerSample;
  uint32_t sampleRate;

  file.read((uint8_t *)&fmtChunkSize, 4);
  file.read((uint8_t *)&audioFormat, 2);
  file.read((uint8_t *)&numChannels, 2);
  file.read((uint8_t *)&sampleRate, 4);
  file.seek(file.position() + 6);  // skip byteRate (4) + blockAlign (2)
  file.read((uint8_t *)&bitsPerSample, 2);

  // Skip any extra fmt bytes.
  if (fmtChunkSize > 16) {
    file.seek(file.position() + (fmtChunkSize - 16));
  }

  if (audioFormat != 1) {
    LOG_E(LOG_TAG_AUDIO, "WAV: not PCM (format=%u)", audioFormat);
    file.close();
    return false;
  }
  if (sampleRate < 8000 || sampleRate > 48000) {
    LOG_E(LOG_TAG_AUDIO, "WAV: unsupported sample rate %u", sampleRate);
    file.close();
    return false;
  }
  if (bitsPerSample != 8 && bitsPerSample != 16) {
    LOG_E(LOG_TAG_AUDIO, "WAV: unsupported bit depth %u", bitsPerSample);
    file.close();
    return false;
  }

  // ── Find the data chunk ────────────────────────────────────────────────────
  uint32_t dataSize = 0;
  bool dataFound = false;
  while (file.available() >= 8) {
    file.read(tag, 4);
    uint32_t chunkSize;
    file.read((uint8_t *)&chunkSize, 4);
    if (memcmp(tag, "data", 4) == 0) {
      dataSize = chunkSize;
      dataFound = true;
      break;
    }
    if (chunkSize > 0) {
      file.seek(file.position() + chunkSize);
    }
  }

  if (!dataFound) {
    LOG_E(LOG_TAG_AUDIO, "WAV: data chunk not found");
    file.close();
    return false;
  }

  if (numChannels != 1 && numChannels != 2) {
    LOG_E(LOG_TAG_AUDIO, "WAV: unsupported channel count %u", numChannels);
    file.close();
    return false;
  }
  const uint32_t dataOffset = file.position();
  const uint32_t availableData = fileSize > dataOffset ? fileSize - dataOffset : 0;
  // Streamed WAV writers (Groq TTS piped responses) pre-fill the data chunk
  // size with the "unknown length" placeholder 0xFFFFFFFF (or 0). The bytes
  // on disk are complete — clamp to the actual file payload instead of
  // rejecting the file as truncated (the spoken AI reminder otherwise passed
  // through playWavFile() instantly with silence on every repeat).
  if (dataSize == 0xFFFFFFFF || dataSize == 0) {
    LOG_I(LOG_TAG_AUDIO, "WAV: streamed writer declared no data length — using file bytes (%u)",
          (unsigned)availableData);
    dataSize = availableData;
  } else if (dataSize > availableData) {
    LOG_E(LOG_TAG_AUDIO, "WAV truncated on SD: %s declares %u data bytes, file has %u",
          path.c_str(), (unsigned)dataSize, (unsigned)availableData);
    file.close();
    return false;
  }

  LOG_D(LOG_TAG_AUDIO, "WAV: %u Hz, %u bit, %u ch, %u bytes",
    sampleRate, bitsPerSample, numChannels, dataSize);

  // ── Configure I²S for this file's sample rate ──────────────────────────────
  if (!configureI2S(sampleRate)) {
    file.close();
    return false;
  }

  // ── Read and play PCM data ─────────────────────────────────────────────────
  const size_t bufSize = 1024;
  uint8_t *readBuf = (uint8_t *)malloc(bufSize);
  int16_t *outBuf = (int16_t *)malloc(bufSize);
  if (!readBuf || !outBuf) {
    LOG_E(LOG_TAG_AUDIO, "WAV: out of memory");
    free(readBuf);
    free(outBuf);
    file.close();
    return false;
  }

  uint32_t dataRemaining = dataSize;
  bool outputComplete = true;
  uint32_t bytesPerFrame = numChannels * (bitsPerSample / 8);
  uint32_t durationMs = bytesPerFrame > 0 && sampleRate > 0
    ? (uint32_t)(((uint64_t)dataSize * 1000ULL) /
                 ((uint64_t)sampleRate * bytesPerFrame))
    : 0;
  uint32_t playedFrames = 0;
  uint32_t lastProgressMs = 0;
  updatePlaybackProgress(0, durationMs);

  while (s_state == PlaybackState::PLAYING && dataRemaining > 0) {
    uint16_t bytesToRead = (dataRemaining > bufSize) ? (uint16_t)bufSize : (uint16_t)dataRemaining;
    uint16_t bytesRead = file.read(readBuf, bytesToRead);
    if (bytesRead == 0) break;
    dataRemaining -= bytesRead;

    uint16_t outSamples = 0;

    if (bitsPerSample == 16 && numChannels == 1) {
      uint16_t numFrames = bytesRead / 2;
      if (bytesRead & 1U) {
        dataRemaining++;
        LOG_E(LOG_TAG_AUDIO, "WAV: incomplete 16-bit sample (%u bytes read)", bytesRead);
        break;
      }
      memcpy(outBuf, readBuf, numFrames * 2);
      outSamples = numFrames;
    } else if (bitsPerSample == 16 && numChannels == 2) {
      uint16_t numFrames = bytesRead / 4;
      for (uint16_t i = 0; i < numFrames; i++) {
        outBuf[i] = ((int16_t *)readBuf)[i * 2];  // left channel only
      }
      outSamples = numFrames;
    } else if (bitsPerSample == 8 && numChannels == 1) {
      uint16_t numFrames = bytesRead;
      for (uint16_t i = 0; i < numFrames; i++) {
        outBuf[i] = (int16_t)((readBuf[i] - 128) * 256);
      }
      outSamples = numFrames;
    } else if (bitsPerSample == 8 && numChannels == 2) {
      uint16_t numFrames = bytesRead / 2;
      for (uint16_t i = 0; i < numFrames; i++) {
        outBuf[i] = (int16_t)((readBuf[i * 2] - 128) * 256);  // left channel
      }
      outSamples = numFrames;
    }

    if (writePcm(outBuf, outSamples, sampleRate) != outSamples) {
      outputComplete = false;
      LOG_E(LOG_TAG_AUDIO, "WAV: I²S accepted fewer samples than requested");
      break;
    }
    playedFrames += outSamples;
    uint32_t positionMs = (uint32_t)(((uint64_t)playedFrames * 1000ULL) / sampleRate);
    if (positionMs - lastProgressMs >= 100 || dataRemaining == 0) {
      // taskLoop marks 100% only after the final I²S DMA tail has drained.
      updatePlaybackProgress(positionMs, durationMs, false);
      lastProgressMs = positionMs;
    }

    // Handle pause.
    while (s_state == PlaybackState::PAUSED) {
      vTaskDelay(pdMS_TO_TICKS(50));
    }
  }

  // The loop above leaves early either at the declared end of the data chunk
  // or when the file ran out first. An early exit means the WAV on disk is
  // shorter than it claims: playback stops mid-reply, yet the task would
  // otherwise report a NORMAL completion. Log the real stop reason with byte
  // counts (no behavior change) so a field log can prove a truncated TTS file.
  const bool naturallyComplete = dataRemaining == 0 && outputComplete;
  if (!naturallyComplete) {
    LOG_W(LOG_TAG_AUDIO, "WAV playback incomplete: %s played %u of %u data bytes (state=%d)",
          path.c_str(), (unsigned)(dataSize - dataRemaining), (unsigned)dataSize, (int)s_state);
  }
  free(readBuf);
  free(outBuf);
  file.close();
  if (naturallyComplete) {
    LOG_D(LOG_TAG_AUDIO, "WAV playback complete: %s", path.c_str());
  }
  return naturallyComplete;
}
