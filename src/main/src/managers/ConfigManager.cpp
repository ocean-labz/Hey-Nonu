/**
 * ConfigManager.cpp — NVS-backed persistent configuration.
 * See: docs/FIRMWARE_DESIGN.md §4.1
 */
#include "ConfigManager.h"
#include "src/config/defaults.h"
#include "src/utils/logger.h"

#include <nvs_flash.h>
#include <nvs.h>

bool ConfigManager::s_initialized = false;

bool ConfigManager::begin() {
  esp_err_t err = nvs_flash_init();
  if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    LOG_W(LOG_TAG_CONFIG, "NVS partition needs erase, reformatting...");
    ESP_ERROR_CHECK(nvs_flash_erase());
    err = nvs_flash_init();
  }
  if (err != ESP_OK) {
    LOG_E(LOG_TAG_CONFIG, "NVS init failed: %s", esp_err_to_name(err));
    return false;
  }

  s_initialized = true;
  LOG_I(LOG_TAG_CONFIG, "NVS initialized (namespace: %s)", NVS_NAMESPACE_CONFIG);
  return true;
}

static nvs_handle_t openNVS() {
  nvs_handle_t handle;
  esp_err_t err = nvs_open(NVS_NAMESPACE_CONFIG, NVS_READWRITE, &handle);
  if (err != ESP_OK) {
    LOG_E(LOG_TAG_CONFIG, "NVS open failed: %s", esp_err_to_name(err));
    return 0;
  }
  return handle;
}

// ─── String ──────────────────────────────────────────────────────────────────
String ConfigManager::getString(const char *key, const String &defaultValue) {
  if (!s_initialized) return defaultValue;

  nvs_handle_t h = openNVS();
  if (!h) return defaultValue;

  size_t requiredSize = 0;
  esp_err_t err = nvs_get_str(h, key, nullptr, &requiredSize);

  if (err != ESP_OK || requiredSize == 0) {
    nvs_close(h);
    return defaultValue;
  }

  char *buf = (char *)malloc(requiredSize);
  if (!buf) {
    nvs_close(h);
    return defaultValue;
  }

  err = nvs_get_str(h, key, buf, &requiredSize);
  nvs_close(h);

  if (err != ESP_OK) {
    free(buf);
    return defaultValue;
  }

  String result(buf);
  free(buf);
  return result;
}

bool ConfigManager::setString(const char *key, const String &value) {
  if (!s_initialized) return false;

  nvs_handle_t h = openNVS();
  if (!h) return false;

  esp_err_t err = nvs_set_str(h, key, value.c_str());
  if (err == ESP_OK) err = nvs_commit(h);
  nvs_close(h);

  if (err != ESP_OK) {
    LOG_E(LOG_TAG_CONFIG, "setString(%s) failed: %s", key, esp_err_to_name(err));
    return false;
  }
  return true;
}

// ─── Int ────────────────────────────────────────────────────────────────────
int ConfigManager::getInt(const char *key, int defaultValue) {
  if (!s_initialized) return defaultValue;

  nvs_handle_t h = openNVS();
  if (!h) return defaultValue;

  int32_t value;
  esp_err_t err = nvs_get_i32(h, key, &value);
  nvs_close(h);

  if (err != ESP_OK) return defaultValue;
  return value;
}

bool ConfigManager::setInt(const char *key, int value) {
  if (!s_initialized) return false;

  nvs_handle_t h = openNVS();
  if (!h) return false;

  esp_err_t err = nvs_set_i32(h, key, value);
  if (err == ESP_OK) err = nvs_commit(h);
  nvs_close(h);

  if (err != ESP_OK) {
    LOG_E(LOG_TAG_CONFIG, "setInt(%s) failed: %s", key, esp_err_to_name(err));
    return false;
  }
  return true;
}

// ─── Bool ────────────────────────────────────────────────────────────────────
bool ConfigManager::getBool(const char *key, bool defaultValue) {
  return getInt(key, defaultValue ? 1 : 0) != 0;
}

bool ConfigManager::setBool(const char *key, bool value) {
  return setInt(key, value ? 1 : 0);
}

// ─── Float ───────────────────────────────────────────────────────────────────
float ConfigManager::getFloat(const char *key, float defaultValue) {
  if (!s_initialized) return defaultValue;

  nvs_handle_t h = openNVS();
  if (!h) return defaultValue;

  size_t requiredSize = 0;
  esp_err_t err = nvs_get_blob(h, key, nullptr, &requiredSize);

  if (err != ESP_OK || requiredSize != sizeof(float)) {
    nvs_close(h);
    return defaultValue;
  }

  float value;
  err = nvs_get_blob(h, key, &value, &requiredSize);
  nvs_close(h);

  if (err != ESP_OK) return defaultValue;
  return value;
}

bool ConfigManager::setFloat(const char *key, float value) {
  if (!s_initialized) return false;

  nvs_handle_t h = openNVS();
  if (!h) return false;

  esp_err_t err = nvs_set_blob(h, key, &value, sizeof(float));
  if (err == ESP_OK) err = nvs_commit(h);
  nvs_close(h);

  if (err != ESP_OK) {
    LOG_E(LOG_TAG_CONFIG, "setFloat(%s) failed: %s", key, esp_err_to_name(err));
    return false;
  }
  return true;
}

// ─── Misc ────────────────────────────────────────────────────────────────────
bool ConfigManager::remove(const char *key) {
  if (!s_initialized) return false;

  nvs_handle_t h = openNVS();
  if (!h) return false;

  esp_err_t err = nvs_erase_key(h, key);
  if (err == ESP_OK) err = nvs_commit(h);
  nvs_close(h);

  return err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND;
}

bool ConfigManager::hasKey(const char *key) {
  if (!s_initialized) return false;

  nvs_handle_t h = openNVS();
  if (!h) return false;

  size_t requiredSize = 0;
  esp_err_t err = nvs_get_str(h, key, nullptr, &requiredSize);
  nvs_close(h);

  return err == ESP_OK;
}

void ConfigManager::factoryReset() {
  LOG_W(LOG_TAG_CONFIG, "Factory reset — erasing all NVS keys");

  if (!s_initialized) return;

  nvs_handle_t h = openNVS();
  if (!h) return;

  nvs_erase_all(h);
  nvs_commit(h);
  nvs_close(h);

  LOG_I(LOG_TAG_CONFIG, "Factory reset complete");
}
