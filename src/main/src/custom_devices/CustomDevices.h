/**
 * CustomDevices.h — the ONE place a user adds a new hardware device.
 *
 * Each module contributes exactly two things — an #include of its .h (at the
 * TOP, outside any namespace so device code stays at global scope exactly as
 * written in the .cpp) and one line in the registerAllDevices() dispatcher
 * (see src/custom_devices/README.md §5 for the step-by-step cookbook).
 *
 * registerAllDevices() runs each module's registerTools() at boot in THIS
 * order, so tool-name collisions are resolved first-come-first-served and
 * show up in the boot log ("Tool registered: ..." vs "duplicate rejected").
 *
 * Adding new hardware NEVER touches the McpServer core or
 * ConversationManager — only this header.
 */
#pragma once

// ─── Device module includes (module code lives at GLOBAL scope) ─────────────
#include "src/custom_devices/RgbLed/RgbLed.h"
// #include "src/custom_devices/aquarium_light.h"   ← example for your next device

// ─── Boot dispatcher: add ONE line per device below ─────────────────────────
// Order matters only for duplicate tool names (first registered wins).
namespace CustomDeviceList {
inline void registerAllDevices() {
  // Shipped example device (WS2812B on GPIO14, see RgbLed.h). Comment this
  // line out if your board has no addressable LED wired on that pin.
  registerRgbLedTools();
  // registerAquariumLightTools();   ← example for your next device
}
}  // namespace CustomDeviceList
