/**
 * mdns_resolver.h — Resolve `.local` mDNS/Bonjour hostnames on the ESP32.
 *
 * The ESP32 LWIP DNS resolver does NOT resolve `.local` names by default.
 * This utility uses the built-in ESPmDNS stack and a backend UDP beacon
 * fallback to return a dotted-quad IP string, including on access points that
 * filter multicast DNS between Wi-Fi clients.
 *
 * Usage:
 *   String ip = MdnsResolver::resolveHost("ai-kids-bridge.local");
 *   String url = MdnsResolver::resolveUrl("http://ai-kids-bridge.local:5001/asr");
 *
 * If the host is NOT a `.local` name, or resolution fails, the original
 * string is returned unchanged so callers fall back to normal DNS / IP.
 *
 * See: docs/FIRMWARE_DESIGN.md §4.2 (mDNS service discovery)
 */
#pragma once

#include <Arduino.h>

namespace MdnsResolver {

/**
 * Resolve a `.local` hostname to a dotted-quad IPv4 string.
 * Returns "" on failure (or if the host is not a `.local` name and cannot
 * be resolved). For non-`.local` hosts, returns the input unchanged.
 *
 * @param host  e.g. "ai-kids-bridge.local"
 * @return      e.g. "192.0.2.10", or "" if unresolved, or the original
 *              host if it is not a `.local` name.
 */
String resolveHost(const String &host);

/**
 * Rewrite a full URL, replacing any `.local` hostname with its resolved IP.
 * Preserves scheme, port, and path. If the host is not `.local` or cannot
 * be resolved, the original URL is returned unchanged.
 *
 * Example:
 *   "http://ai-kids-bridge.local:5001/asr"
 *   -> "http://192.0.2.10:5001/asr"
 */
String resolveUrl(const String &url);

}  // namespace MdnsResolver
