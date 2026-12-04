/**
 * PairingManager.h — Device pairing via OTP.
 * See: docs/FIRMWARE_DESIGN.md §4.3, docs/SECURITY.md
 */
#pragma once

#include <Arduino.h>

class PairingManager {
public:
  /** Initialize — generates device ID if not present. */
  static void begin();

  /** Returns true if device is paired. */
  static bool isPaired();

  /**
   * Start pairing mode — generate OTP, show on display.
   * OTP is valid for PAIRING_OTP_TTL_MS (10 minutes).
   */
  static void startPairing();

  /** Returns the current OTP (or empty if not in pairing mode). */
  static String getCurrentOTP();

  /** Returns true if OTP is still valid (not expired). */
  static bool isOTPValid();

  /** Returns the device ID. */
  static String getDeviceId();

  /** Returns the device name. */
  static String getDeviceName();

  /**
   * Complete pairing — store the device token and mark as paired.
   * Called after backend confirms OTP verification.
   */
  static void completePairing(const String &deviceToken);

  /** Reset pairing state (factory reset). */
  static void reset();

private:
  static String s_deviceId;
  static String s_deviceName;
  static String s_otp;
  static unsigned long s_otpGeneratedAt;

  static String generateDeviceId();
  static String generateOTP();
};
