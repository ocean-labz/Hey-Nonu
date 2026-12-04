# Custom Hardware Modules (MCP Tools)

This folder is the **user extension point** of the HeyNonu firmware. Each
module here adds its own hardware (RGB LED, relay, sensor, motor, …) and
exposes it to the AI as **MCP tools**, so the child can control it with
natural voice commands:

```
"Set the RGB LED to pink."  →  tool `self.rgb.set_color { r:255, g:0, b:255 }`
```

The AI never commands hardware directly — it can only pick from the tools
that the firmware actually registered at boot.

---

## 1. How a device module works

Every module is one `.h` + `.cpp` pair in this folder:

| File        | Contains                                                        |
|-------------|-----------------------------------------------------------------|
| `<dev>.h`   | class declaration, pin/config constants, `registerTools()` decl |
| `<dev>.cpp` | hardware init, executor functions, `registerTools()` definition |

A module that wants to be part of the firmware does **two** things:

1. Include `McpServer.h` (the central tool registry).
2. In `src/custom_devices/CustomDevices.h` add TWO lines:

   ```cpp
   #include "src/custom_devices/my_device.h"          // with the other includes, at the TOP
   registerMyDeviceTools();                            // inside registerAllDevices(), below
   ```

   IMPORTANT: keep the `#include` lines at the TOP of CustomDevices.h,
   OUTSIDE the `namespace CustomDeviceList { }` block — including a device
   header INSIDE the namespace renames its functions
   (`CustomDeviceList::registerMyDeviceTools()`), which then never link...
   (the exact bug that produced `undefined reference to registerRgbLedTools()`).

   (see `CustomDevices.h` — the RGB example shows exactly where)

That's it. **No core-file edits.** The registry calls each module's
`registerTools()` at boot; each module calls `McpServer::addTool(...)` with
its own tools. Adding a second module = dropping its files here + two lines.

---

## 2. The registration API (`McpServer::addTool`)

```cpp
McpServer::addTool(
  "self.rgb.set_color",                     // unique tool name (see §3)
  "Sets the RGB LED color (0–255 each)",    // shown to the LLM
  {                                         // parameter list (may be {} for none)
    McpServer::Param("r", "integer", "Red channel 0-255"),
    McpServer::Param("g", "integer", "Green channel 0-255"),
    McpServer::Param("b", "integer", "Blue channel 0-255")},
  [](const JsonObject &args, String &out) { // executor function
    int r = args["r"] | 0;                  // args may lack keys — use | default
    // validate + run
    ...
    out = "RGB LED set to RGB(" + String(r) + "," + ... + ")";  // human-readable result
    return true;                            // false → error-wrapped result
  });
```

* `args` — the tool-call arguments as an ArduinoJson object. Always validate:
  out-of-range → clamp or reject and return `false` with a helpful message.
* `out` — plain-text result the AI speaks back to the child, e.g.
  `"The led is now pink."`. Keep it short, spoken-style, no JSON.
* Return `false` → the result is wrapped as an error string the AI reports
  ("sorry, the light didn't turn on") without crashing the turn.

Executor caveats:

* Runs on the **conversation task** (its own 16 KB stack), never on the mic
  task or loopTask — audio capture/playback, SD-card and display state are
  untouched. Keep quick (GPIO writes, ledc writes, one sensor read).
* If your delay must be >= 10 ms inside an executor, use `vTaskDelay` not
  `delay` if possible; the task sleeps while hardware settles.
* Blocking > ~1 s in an executor is a design smell — split it into a tool
  that starts the action and one that polls a status tool instead.

---

## 3. Tool naming & parameter schemas

* **Name must be unique across the device** (registry rejects duplicates and
  logs an error at boot). Prefix tools with `self.` — the example uses
  `self.rgb.set_color`.
* **Description** is the main "intent router" input for the LLM: phrase it
  like a voice command ("Turn the aquarium light off") rather than as a
  function signature.
* **Parameters** use real JSON-Schema types: `integer`, `number`, `string`,
  `boolean`. The registry emits a mini per-tool schema listing name, type and
  description — the LLM respects that shape when filling arguments.
* Sensor-style tools should read the sensor and encode the answer as text for
  `out`, e.g. `"Water level is 62% high."` with a return of `true`; the kid
  hears that string.

---

## 4. Filled-in example device (reference)

`src/custom_devices/RgbLed/` ships a complete module:

```
RgbLed.h   — pin + LED count config (defaults to GPIO 14 = BOARD_LED WS2812B),
             class RgbLedDevice (apply/setColor state) + registerTools() decl
RgbLed.cpp — init + registerTools(), four tool registrations (set_color,
             set_brightness, turn_on, turn_off)
```

The example is ACTIVE by default via `registerRgbLedTools();` inside
`registerAllDevices()` in `src/custom_devices/CustomDevices.h` — comment that
line out (and its `#include`) if you don't have an LED on GPIO 14.

---

## 5. Adding your own device — cookbook

1. **Wire the hardware** (LED strip, relay, sensor…) and quietly note the
   GPIO pin — choose one NOT taken by the core (see `src/config/pins.h`).
2. **Create the files**, e.g. `aquarium_light.h` / `aquarium_light.cpp`
   (copied from the RGB example is easiest).
3. **Add it to CustomDevices.h**: the `#include` with the other includes at
   the TOP (OUTSIDE any namespace!), and one call inside `registerAllDevices()`:
   ```cpp
   #include "src/custom_devices/aquarium_light.h"      // top of file, outside namespace
   // ... inside namespace CustomDeviceList { registerAllDevices() }:
   registerAquariumLightTools();
   ```
4. Inside your `.cpp`, define `registerTools()` and register the tools using
   the API in §2. Make descriptions voice-oriented and short.
5. Compile (Arduino IDE → tools → sketch → compile). Boot the device, connect
   Wi-Fi normally, and speak a command like *"Turn the aquarium light off"* —
   the serial monitor (115200) shows the sequence:
   `[CONV] tools provided by registry` → `[TOOL] calling: self.aqua.light_off`
   → `[TOOL] result: Light is off` → TTS reads the result.
6. If the device is not invoked: re-read the tool description — the AI picks
   the tool that best matches the phrase, so unclear descriptions route to the
   wrong tool.

---

## 6. What's automated for you

* The registry serializes all registered tools into the OpenAI/Groq
  `chat.completions.create` request with **exactly one round-trip:
  user utterance in → one-or-more named tool calls → hardware executed →
  tool results posted back → final spoken sentence out** (2 LLM round-trips
  total per command, in the tested sequential pattern — no streaming needed).
* Argument validation happens per the schemas in §2 + your own sanity checks
  in the executor, so the AI cannot crash the device by passing garbage.
* The device never needs to talk to the AI broker/bridge itself — MCP here is
  syntactic: the LLM decides the tool call and the device runs it locally,
  over the normal STT → LLM → TTS conversation task, no extra cloud, MQTT
  topic or bridge service.

---

## 7. Do NOT in a custom device

* Commit or touch any manager file (DisplayManager, AudioManager, …) — the
  contract is that custom modules only *call* the existing stack, not modify it.
* Block the conversation task with long loops. Use `vTaskDelay` for waits > 10 ms.
* Change mic / speaker / SD / display / BOOT-button wiring inside a custom
  device executor — those subsystems are owned by their own managers.
* Hardcode API keys, secrets, or Wi-Fi passwords — devices are hardware only.
* Use pins 39–48 for anything (core pins): those are taken by mic, speaker,
  SD, TFT and the built-in button. Pick from 4–18, 21, or other free GPIOs
  documented in `src/config/pins.h`.
