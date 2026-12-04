/**
 * McpServer.cpp — implementation of the central tool registry.
 * See McpServer.h for the design contract.
 */
#include "McpServer.h"
#include "src/utils/logger.h"

std::vector<McpServer::Tool> McpServer::s_tools;
bool McpServer::s_locked = false;

bool McpServer::addTool(const char *name, const char *description,
                        std::vector<Param> params, ToolHandler handler) {
  if (name == nullptr || name[0] == '\0') {
    LOG_E(LOG_TAG_MCP, "addTool rejected: empty name");
    return false;
  }
  if (description == nullptr || description[0] == '\0') {
    LOG_E(LOG_TAG_MCP, "addTool %s rejected: empty description (the LLM needs it)",
          name);
    return false;
  }
  if (handler == nullptr) {
    LOG_E(LOG_TAG_MCP, "addTool %s rejected: null handler", name);
    return false;
  }
  if (s_locked) {
    LOG_E(LOG_TAG_MCP, "addTool %s rejected: registration closed (boot-only)",
          name);
    return false;
  }
  if (hasTool(name)) {
    LOG_E(LOG_TAG_MCP, "addTool %s rejected: duplicate tool name", name);
    return false;
  }
  // Duplicate param names within one tool would confuse the schema.
  for (size_t i = 0; i < params.size(); i++) {
    for (size_t j = i + 1; j < params.size(); j++) {
      if (strcmp(params[i].name, params[j].name) == 0) {
        LOG_E(LOG_TAG_MCP, "addTool %s rejected: duplicate param '%s'",
              name, params[i].name);
        return false;
      }
    }
  }

  Tool t;
  t.name = name;
  t.description = description;
  t.params = params;
  t.handler = handler;
  s_tools.push_back(t);
  LOG_I(LOG_TAG_MCP, "Tool registered: %s (%u params) — %s",
        name, (unsigned)params.size(), description);
  return true;
}

size_t McpServer::toolCount() { return s_tools.size(); }

bool McpServer::hasTool(const char *name) {
  for (const auto &t : s_tools) {
    if (strcmp(t.name, name) == 0) return true;
  }
  return false;
}

bool McpServer::invokeTool(const char *name, const JsonObject &args, String &outText) {
  s_locked = true;  // first invocation closes the registry (safety)
  if (name == nullptr) {
    outText = "Malformed tool call.";
    return false;
  }
  for (const auto &t : s_tools) {
    if (strcmp(t.name, name) == 0) {
      LOG_I(LOG_TAG_MCP, "Invoking: %s", name);
      bool ok = t.handler(args, outText);
      LOG_I(LOG_TAG_MCP, "Result: %s (%s)", ok ? "ok" : "FAIL",
            outText.c_str());
      return ok;
    }
  }
  LOG_W(LOG_TAG_MCP, "Tool not found: %s", name);
  outText = String("Unknown tool: ") + name;
  return false;
}

String McpServer::serializeToolsJson() {
  if (s_tools.empty()) return "";

  String out = "[";
  for (size_t i = 0; i < s_tools.size(); i++) {
    const Tool &t = s_tools[i];
    if (i > 0) out += ",";
    out += "{\"type\":\"function\",\"function\":{\"name\":\"";
    out += t.name;
    out += "\",\"description\":\"";
    out += t.description;  // registry-validated: no quotes/newlines in descriptions
    out += "\",\"parameters\":{\"type\":\"object\",\"properties\":{";

    for (size_t p = 0; p < t.params.size(); p++) {
      const Param &pa = t.params[p];
      if (p > 0) out += ",";
      out += "\"";
      out += pa.name;
      out += "\":{\"type\":\"";
      out += pa.type;
      out += "\",\"description\":\"";
      out += pa.description;
      out += "\"}";
    }
    out += "}";

    // Emit "required" only for tools that actually have required params —
    // an empty required array confuses some models (Groq's gpt-oss rejects it).
    String req = "";
    for (size_t p = 0; p < t.params.size(); p++) {
      if (t.params[p].required) {
        if (req.length() > 0) req += ",";
        req += "\"";
        req += t.params[p].name;
        req += "\"";
      }
    }
    if (req.length() > 0) {
      out += ",\"required\":[";
      out += req;
      out += "]";
    }
    out += "}}}";
  }
  out += "]";
  return out;
}
