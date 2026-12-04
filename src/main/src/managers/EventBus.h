/**
 * EventBus.h — Tiny publish/subscribe bus that decouples managers.
 * See: docs/FIRMWARE_DESIGN.md §3
 *
 * Subscribers run on the main loop task (cooperative) to avoid concurrency
 * issues; heavy work is dispatched to worker tasks.
 */
#pragma once

#include <Arduino.h>
#include <functional>
#include <vector>

// ─── Event topics ────────────────────────────────────────────────────────────
enum class EventTopic {
  // Wi-Fi
  WifiConnected,
  WifiDisconnected,
  // Pairing
  PairingStart,
  PairingSuccess,
  PairingFail,
  // SD card
  SdMounted,
  SdRemoved,
  SdFull,
  // Voice
  VoiceIntent,  // payload: VoiceIntent struct
  // Input
  ButtonPressed,  // BOOT button press (no payload)
  // Playback
  PlaybackStarted,
  PlaybackStopped,
  PlaybackEnded,
  TrackChanged,
  // Scheduler
  ScheduleTrigger,  // payload: schedule id / media ref
  // Analytics
  AnalyticsPlay,  // payload: play event
  // Sync
  SyncManifest,
  SyncComplete,
  // OTA
  OtaStart,
  OtaProgress,
  OtaDone,
  OtaFail,
  // AI Recording
  AiRecordingComplete,  // payload: AiRecordingMetadata struct
  AiRecordingFailed,   // payload: error message string
  // Settings
  SettingsChanged,
  // Display
  DisplayRefresh,
  // Cloud commands
  CommandFromCloud,  // payload: MQTT command JSON string
};

// ─── Subscriber type ──────────────────────────────────────────────────────────
using Subscriber = std::function<void(const void *payload)>;

// ─── Subscription handle (for unsubscription) ────────────────────────────────
using SubscriptionId = size_t;

// ─── EventBus API ────────────────────────────────────────────────────────────
namespace EventBus {

/**
 * Subscribe to a topic. Returns a subscription ID for later removal.
 * Thread-safe: can be called from any task.
 */
SubscriptionId subscribe(EventTopic topic, Subscriber sub);

/**
 * Unsubscribe a previously registered subscription.
 */
void unsubscribe(SubscriptionId id);

/**
 * Publish an event to all subscribers of the topic.
 * Subscribers are called synchronously on the caller's task.
 * For heavy work, subscribers should dispatch to a worker task.
 */
void publish(EventTopic topic, const void *payload = nullptr);

/**
 * Process pending events (called from main loop).
 * Currently events are dispatched synchronously in publish(),
 * but this is reserved for a future queue-based dispatch.
 */
void dispatch();

}  // namespace EventBus
