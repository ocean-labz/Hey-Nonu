/**
 * McpServer.h — Central MCP-style tool registry (Arduino adaptation).
 *
 * The attached ESP-IDF reference (xiaozhi bread-compact-wifi) exposes custom
 * hardware to the on-device LLM through a McpServer singleton:
 *
 *   McpServer::GetInstance().AddTool("self.relay.turn_on", "desc",
 *                                    PropertyList(), handler);
 *
 * This is the SAME pattern, ported to the Arduino framework: a static tool
 * registry where each custom-device module registers tools at boot, and the
 * conversation pipeline (ConversationManager) serializes them into the LLM
 * tool-calling round-trip.
 *
 * Division of labor (so that "MCP" here stays protocol-shaped, not a new
 * protocol):
 *
 *   .h/.cpp module (src/custom_devices/) → owns HARDWARE. init() + executors.
 *   McpServer (this file)             → owns the REGISTRY. Name/desc/params/
 *                                       result plumbing, uniqueness checks,
 *                                       JSON serialization of the tool list
 *                                       for the Chat Completions API.
 *   ConversationManager               → owns the TRANSPORT. Sends "tools"
 *                                       in the chat-completions request,
 *                                       receives tool_calls, calls
 *                                       McpServer::invokeTool(), feeds the
 *                                       result back for the final turn.
 *
 * Adding new hardware NEVER touches this file — see src/custom_devices/README.md.
 */
#pragma once

#include <Arduino.h>
#include <ArduinoJson.h>
#include <vector>

// LOG tag (existing logger convention).
#define LOG_TAG_MCP "MCP"

class McpServer {
public:
  // ─── Parameter descriptor (miniature of the reference's Property) ────────
  // One input parameter of a tool. Kept simple on purpose: the S3 has plenty
  // of RAM but the LLM deserves a SHORT, clear schema, not a full JSON-Schema
  // document per tool.
  struct Param {
    const char *name;        // e.g. "r"
    const char *type;        // JSON-Schema type: "integer"|"number"|"string"|"boolean"
    const char *description; // e.g. "Red channel 0-255"
    bool required;           // REQUIRED params are always sent; optional ones the LLM may skip

    Param(const char *n, const char *t, const char *d, bool req = true)
      : name(n), type(t), description(d), required(req) {}
  };

  // ─── Tool descriptor ──────────────────────────────────────────────────────
  // name        : globally-unique, e.g. "self.rgb.set_color"
  // description : voice-oriented sentence the LLM reads to pick the tool
  // params      : input schema (may be empty for tools like "turn_off")
  // handler     : the actual hardware action (called on the conversation task)
  //               args     = tool-call arguments (JsonObject from the LLM)
  //               outText  = spoken-style result the device says to the child
  //               return   = true on success, false on failure (outText then
  //                          should describe what went wrong)
  using ToolHandler = bool (*)(const JsonObject &args, String &outText);

  struct Tool {
    const char *name;
    const char *description;
    std::vector<Param> params;
    ToolHandler handler;
  };

  // ─── Registry ─────────────────────────────────────────────────────────────

  /** Register a tool. Returns false (and logs) if name is missing, duplicate,
   *  handler null, or a param name duplicates within the tool. */
  static bool addTool(const char *name, const char *description,
                      std::vector<Param> params, ToolHandler handler);

  /** Number of registered tools (for boot logging / debug). */
  static size_t toolCount();

  /** True if `name` is already registered. */
  static bool hasTool(const char *name);

  /**
   * Execute a tool by name with JSON arguments. Invoked by ConversationManager
   * when the LLM emitted a tool_call. Wraps the handler so a C++ exception or
   * missing keys never crashes the turn:
   *   - unknown tool        → outText="Unknown tool X", returns false
   *   - handler returns false → returned as-is (failure)
   *   - handler returns true  → returned as-is (success)
   * `outText` is what gets spoken to the user.
   */
  static bool invokeTool(const char *name, const JsonObject &args, String &outText);

  /**
   * Serialize the registry into the OpenAI/Groq `tools` array of the
   * chat.completions request (function-calling format — the same wire shape
   * the ESP-IDF reference's MCP JSON-RPC would produce on its way to the LLM).
   *
   * Output example (one entry):
   * {
   *   "type": "function",
   *   "function": {
   *     "name": "self.rgb.set_color",
   *     "description": "Set the RGB LED color",
   *     "parameters": {
   *       "type": "object",
   *       "properties": {
   *         "r": {"type":"integer","description":"Red channel 0-255"},
   *         ...
   *       },
   *       "required": ["r","g","b"]
   *     }
   *   }
   * }
   *
   * Returns "" when no tools are registered (the caller then simply omits
   * the "tools" field, preserving the pre-MCP behaviour exactly).
   */
  static String serializeToolsJson();

private:
  McpServer() = default;  // static-only class
  static std::vector<Tool> s_tools;
  static bool s_locked;  // set after first use — registration must happen at boot
};
