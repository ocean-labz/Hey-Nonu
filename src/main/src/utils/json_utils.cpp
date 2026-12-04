/**
 * json_utils.cpp — ArduinoJson parse/build helpers.
 * See: docs/FIRMWARE_DESIGN.md §4.18
 */
#include "json_utils.h"
#include "src/utils/logger.h"

namespace JsonUtils {

bool parse(const String &json, JsonDocument &doc) {
  DeserializationError err = deserializeJson(doc, json);
  if (err) {
    LOG_E(LOG_TAG_API, "JSON parse error: %s", err.c_str());
    return false;
  }
  return true;
}

String stringify(const JsonDocument &doc) {
  String output;
  serializeJson(doc, output);
  return output;
}

}  // namespace JsonUtils
