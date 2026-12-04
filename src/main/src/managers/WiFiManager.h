/**
 * WiFiManager.h — Wi-Fi connection + captive portal setup.
 * See: docs/FIRMWARE_DESIGN.md §4.2
 */
#pragma once

#include <Arduino.h>

#include "src/config/defaults.h"

class WiFiManager {
public:
  /**
   * Initialize Wi-Fi at boot.
   *
   * Default flow: if credentials exist in NVS, try that network for a bounded
   * period (WIFI_CONNECT_TIMEOUT_MS) and verify REAL internet access
   * (WIFI_INTERNET_CHECK_TIMEOUT_MS, taken from the remaining budget). Any
   * failure — no credentials, no link, link without internet — starts the SAME
   * SoftAP + captive portal used on first boot. Nothing is retried
   * indefinitely at boot.
   *
   * forceSetup = true (BOOT pressed inside the startup window) skips the saved
   * network entirely and opens the setup portal immediately, so the user can
   * switch networks even when the saved one is perfectly healthy.
   */
  static void begin(bool forceSetup = false);

  /**
   * Call from main loop. Handles reconnection and RSSI monitoring.
   */
  static void tick();

  /** Returns true if connected to Wi-Fi in STA mode. */
  static bool isConnected();

  /** Returns true if Wi-Fi credentials are saved in NVS (fresh-flash == false). */
  static bool hasSavedCredentials();

  /** Returns current RSSI in dBm, or 0 if not connected. */
  static int getRSSI();

  /** Returns the device's IP address as a string. */
  static String getIP();

  /**
   * Start the captive portal (setup mode). `recovery` marks a portal opened
   * automatically because the saved network/internet failed (it stays open
   * until internet is verified again); the default is a user-requested portal.
   */
  static void startSetupPortal(bool recovery = false);

  /** Stop the captive portal and disable the SoftAP radio. */
  static void stopSetupPortal();

  /** Returns true if the captive portal is currently active. */
  static bool isSetupPortalActive();

  /** SoftAP IP while the setup portal is active, else "0.0.0.0". */
  static String getSetupApIP();

  /**
   * Verify ACTUAL internet access — an associated IP / DHCP lease proves
   * nothing about the WAN. Issues one small plain-HTTP request and returns
   * true only on a 2xx/3xx answer. Blocking for at most `timeoutMs`.
   */
  static bool hasInternetAccess(unsigned long timeoutMs = WIFI_INTERNET_CHECK_TIMEOUT_MS);

private:
  static bool s_setupPortalActive;
  static unsigned long s_lastReconnectAttempt;
  static unsigned long s_lastRSSICheck;
  static int s_retryCount;
  static bool s_wasConnected;
  // Portal ownership: a recovery portal must NOT be closed by a link-up of the
  // OLD saved network (the parent still needs the config page). Only a portal
  // whose credentials were just saved closes itself on connect.
  static bool s_portalSaveRequested;
  static bool s_portalRecovery;
  static unsigned long s_portalInternetCheckMs;
};
