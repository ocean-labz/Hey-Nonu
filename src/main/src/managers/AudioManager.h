/**
 * AudioManager.h — MP3/WAV playback via I²S (MAX98357A).
 * See: docs/FIRMWARE_DESIGN.md §4.6, docs/HARDWARE.md §2.3
 *
 * Reuse: decode loop + playlist scan + I²S setup from 01_mp3_player.ino
 */
#pragma once

#include <Arduino.h>
#include <vector>

// ─── Playback modes ──────────────────────────────────────────────────────────
enum class PlaybackMode {
  SINGLE,    // play one file, stop
  LOOP,      // repeat current file
  PLAYLIST,  // play through list, stop at end
  REPEAT,    // repeat entire playlist
  RANDOM,    // shuffle
};

// ─── Playback state ──────────────────────────────────────────────────────────
enum class PlaybackState {
  STOPPED,
  PLAYING,
  PAUSED,
};

// ─── Embedded voice prompts (first-boot onboarding) ─────────────────────────
// Played through the standard MP3 pipeline from flash-embedded assets
// (src/assets/voice_prompts.h). They only run while media is idle so they
// can never interrupt user content.
enum class VoicePrompt : uint8_t {
  NONE,       // nothing queued
  SETUP,      // fresh flash / no Wi-Fi: "please connect me to the internet"
  // Internet up while unpaired: announces "Great! I am connected now", then
  // "Your OTP is <digits>" with each digit spoken separately and a short
  // pause between them, then "enter this code in your app to pair me".
  // Pass the OTP with playVoicePrompt(VoicePrompt::CONNECTED, otp).
  CONNECTED,
};

class AudioManager {
public:
  /** Initialize I²S speaker output. */
  static bool begin();

  /** Play a single file by path. */
  static bool playFile(const String &path);

  /** Play a list of files. */
  static bool playPlaylist(const std::vector<String> &paths, PlaybackMode mode);

  /** Stop playback. */
  static void stop();

  /** Pause playback. */
  static void pause();

  /** Resume playback. */
  static void resume();

  /** Skip to next track. */
  static bool next();

  /** Skip to previous track. */
  static bool prev();

  /** Set volume (0–21). */
  static void setVolume(int volume);

  /** Get current volume. */
  static int getVolume();

  /** Set playback mode. */
  static void setMode(PlaybackMode mode);

  /** Get playback mode. */
  static PlaybackMode getMode();

  /** Returns true if audio is currently playing. */
  static bool isRunning();
  /** Generation changes when a direct PCM stream is canceled. */
  static uint32_t getPcmStreamGeneration();
  /** False while direct PCM owns the shared I²S driver. */
  static bool isPcmStreamActive();
  /** PCM bytes actually handed to I²S during the current stream (resets on begin). */
  static size_t getPcmStreamPlayedBytes();

  /** Returns true if paused. */
  static bool isPaused();

  /** Result of the most recent file playback (true only on natural completion). */
  static bool wasLastPlaybackSuccessful();

  /** Current track progress (0-100, 100 only after natural completion). */
  static int getPlaybackProgress();

  /** Decoded playback position and estimated/exact duration in milliseconds. */
  static uint32_t getPlaybackPositionMs();
  static uint32_t getPlaybackDurationMs();

  /** Get current state. */
  static PlaybackState getState();

  /** Get currently playing file path. */
  static String getCurrentFile();

  /** Get current track index in playlist. */
  static int getCurrentTrackIndex();

  /** Get total tracks in playlist. */
  static int getPlaylistSize();

  /** Queue a brief connection chime; it runs only when normal media is idle. */
  static void playConnectionChime();

  /** Cancel a queued connection chime after connectivity is lost. */
  static void cancelConnectionChime();

  /** Queue the short BOOT-button listening cue. */
  static void playListeningChime();

  // ── Low-level PCM output (conversation task) ────────────────────────────
  // Exposed so ConversationManager can stream synthesized (Groq TTS) audio
  // straight to the speaker — the tested low-latency path — reusing the
  // EXISTING I²S configuration + device volume handling instead of a
  // parallel audio stack. No behavior change for media playback.
  /** Reserve the speaker task while direct PCM is streamed; false if unavailable. */
  static bool beginPcmStream();
  /** Release the speaker task after direct PCM and its DMA tail have completed. */
  static void endPcmStream();
  /** Write mono PCM at the given rate; return samples accepted by I²S DMA. */
  static size_t writePcm(const int16_t *data, size_t samples, int sampleRate);
  /** Wait until queued PCM has played through the I²S DMA buffers. */
  static bool waitForPcmDrain(uint32_t sampleRate);

  /**
   * Queue a first-boot voice prompt; it runs only when media is idle. For
   * VoicePrompt::OTP_ANNOUNCEMENT pass the OTP in |otp| — its digits are
   * copied at queue time so a later regeneration cannot desync the
   * announcement from what was on screen when it was queued.
   */
  static void playVoicePrompt(VoicePrompt prompt, const String &otp = "");

  /** Cancel a queued voice prompt (e.g. user pressed BOOT to talk). */
  static void cancelVoicePrompt();

  /**
   * Queue the dashboard "Test Sound" preview: the embedded preview MP3 is
   * played through the standard MP3 pipeline at the current volume. It runs
   * only when the audio pipeline is idle (STOPPED) so it can never interrupt
   * or glitch media playback; if media is playing, the preview is skipped
   * safely.
   */
  static void playTestSound();

  // ─── AI reminder alert ────────────────────────────────────────────────

  /**
   * Start the AI-reminder alert: repeatedly plays the reminder audio until
   * the user presses BOOT (acknowledge). Non-blocking — a flag is polled on
   * the audio task, and the alert runs only while the pipeline is idle so
   * it never interrupts media playback.
   * @param spokenPath optional SD path to AI-spoken audio ("spoken" mode);
   *        the alert loops THAT file instead of the chime. Empty = chime.
   */
  static void startReminderAlert(const String &spokenPath = "",
                                  bool oneTimeSchedule = false);

  /** Stop the reminder alert immediately (BOOT acknowledge). */
  static void stopReminderAlert();

  /** True while the reminder alert loop is active. */
  static bool isReminderAlertActive();

  // ─── Task management ───────────────────────────────────────────────────────
  /** Start the playback FreeRTOS task. Called from main.ino. */
  static void startTask();

  /** Playback task entry point. */
  static void taskLoop(void *params);

private:
  static PlaybackState s_state;
  static volatile bool s_lastPlaybackSucceeded;
  static PlaybackMode s_mode;
  static int s_volume;
  static int s_currentTrack;
  static std::vector<String> s_playlist;
  static String s_currentFile;
  static TaskHandle_t s_taskHandle;

  // Mutex protecting shared state (s_state, s_currentFile, s_playlist,
  // s_currentTrack) across Core 0 (main loop / event handlers) and Core 1
  // (audio playback task).
  static SemaphoreHandle_t s_mutex;

  // I²S
  static bool s_i2sInitialized;
  // Serializes I²S setup/output. A direct Groq stream holds this for the full
  // sequence; the file decoder owns it only while accessing I²S.
  static SemaphoreHandle_t s_pcmOutputMutex;
  static volatile bool s_pcmStreamActive;
  static volatile bool s_pcmStreamCancelled;
  static volatile bool s_decoderActive;
  static volatile uint32_t s_pcmStreamGeneration;
  static TaskHandle_t s_pcmStreamOwner;
  /** PCM bytes actually handed to I²S in the current stream (reset by beginPcmStream). */
  static volatile size_t s_pcmStreamPlayedBytes;

  // Buffers (static — off stack, per minimp3 requirements)
  static uint8_t s_mp3Buf[4096];       // MP3 input buffer (4 KB, matches 01_mp3_player)
  static int16_t s_pcmBuf[1152 * 2];   // PCM output (stereo, max frame)
  static int16_t s_monoBuf[1152];      // Mono PCM for I²S
  static int16_t s_scaledBuf[1152];    // Volume-scaled mono output (static, no malloc)
  static uint32_t s_currentSampleRate; // Current I²S sample rate (0 = not set)

  // Decoder-owned progress snapshots. Aligned 32-bit reads/writes are atomic on
  // ESP32, so the display can read them without ever blocking the audio task.
  static volatile uint32_t s_positionMs;
  static volatile uint32_t s_durationMs;
  static volatile uint8_t s_playbackProgress;
  static volatile bool s_connectionChimePending;
  static volatile bool s_listeningChimePending;
  static volatile bool s_testSoundPending;
  static volatile bool s_setupPromptPending;
  static volatile bool s_connectedPromptPending;
  // AI reminder alert: set by startReminderAlert(), cleared by
  // stopReminderAlert(). While set, the audio task re-plays the reminder
  // chime whenever the pipeline is idle (STOPPED) — this is what keeps the
  // buzz repeating until the BOOT acknowledge clears it.
  static volatile bool s_reminderAlertActive;
  // Spoken-alert override: non-empty = play this SD file each pass ("spoken"
  // mode). Cleared by stopReminderAlert() / startReminderAlert() with no arg.
  static String s_reminderAlertFile;
  // True when the alert audio came from a ONE-TIME reminder. Such spoken TTS
  // scratch files are deleted when the alert is dismissed (BOOT); recurring
  // reminders keep theirs (regenerated each trigger).
  static bool s_reminderAlertOneTime;

  /** Alert worker: play one chime pass while idle (audio task only). */
  static void playReminderAlertPassIfIdle();
  // OTP digits captured when the announcement was queued (NUL-terminated;
  // 8 digits + NUL covers PAIRING_OTP_LENGTH and a little headroom).
  static volatile char s_otpDigits[9];
  // Set by cancelVoicePrompt()/playVoicePrompt() to abort an in-flight
  // multi-clip announcement between clips.
  static volatile bool s_voicePromptCancelled;

  static bool configureI2S(uint32_t sampleRate);
  static size_t writePcmInternal(const int16_t *data, size_t samples, int sampleRate);
  static bool playMp3File(const String &path);
  static bool playWavFile(const String &path);
  static void playConnectionChimeNow();
  static void playListeningChimeNow();
  static void playSetupPromptNow();
  /**
   * Announce the queued OTP digits: intro clip, then each digit with a
   * short pause, then the outro. Runs on the audio task while idle.
   */
  static void playOtpAnnouncementNow();

  /**
   * Shared body of the voice-prompt playback (adopt PLAYING → decode →
   * restore). Materializes the embedded MP3 to the SD card on first use.
   * Returns false if materialization failed (no SD card, short write).
   */
  static bool playPromptClip(const char *sdPath, const unsigned char *data,
                             uint32_t size);

  /** Adopt PLAYING for the duration of one prompt clip, then restore. */
  static void playEmbeddedPrompt(const char *sdPath);

  /** Materialize an embedded MP3 to the SD card once, then reuse the copy. */
  static bool ensureEmbeddedMp3File(const char *sdPath,
                                    const unsigned char *data,
                                    uint32_t size);
  static bool ensureTestSoundFile();
  static void playTestSoundNow();
  static void resetPlaybackProgress();
  static void updatePlaybackProgress(uint32_t positionMs, uint32_t durationMs,
                                     bool complete = false);
};
