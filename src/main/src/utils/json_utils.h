/**
 * json_utils.h — ArduinoJson parse/build helpers.
 * See: docs/FIRMWARE_DESIGN.md §4.18
 */
#pragma once

#include <ArduinoJson.h>

namespace JsonUtils {

/**
 * Parse a JSON string into a JsonDocument.
 * Returns true on success.
 */
bool parse(const String &json, JsonDocument &doc);

/**
 * Serialize a JsonDocument to a String.
 */
String stringify(const JsonDocument &doc);

}  // namespace JsonUtils
