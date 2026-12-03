#include "ble_diag.h"

#ifdef USE_ESP32

#include <vector>

#include <esp_heap_caps.h>
#include <esp_system.h>

#include "esphome/components/esp32_ble/ble.h"
#include "esphome/core/hal.h"
#include "esphome/core/helpers.h"
#include "esphome/core/log.h"

#ifdef USE_WIFI
#include "esphome/components/wifi/wifi_component.h"
#endif
#ifdef USE_API
#include "esphome/components/api/api_server.h"
#endif

namespace esphome::ble_diag {

static const char *const TAG = "ble_diag";

static constexpr int8_t RSSI_UNKNOWN = -127;

void BLEDiag::setup() {
  uint8_t mac[6];
  get_mac_address_raw(mac);
  this->device_id_[0] = mac[3];
  this->device_id_[1] = mac[4];
  this->device_id_[2] = mac[5];
}

void BLEDiag::loop() {
  // Count falling edges. Cheap enough to poll every loop, and needs no wifi:/api: triggers in YAML.
#ifdef USE_WIFI
  if (wifi::global_wifi_component != nullptr) {
    bool connected = wifi::global_wifi_component->is_connected();
    if (this->wifi_was_connected_ && !connected)
      this->wifi_drops_ = saturating_inc_(this->wifi_drops_);
    this->wifi_was_connected_ = connected;
  }
#endif
#ifdef USE_API
  if (api::global_api_server != nullptr) {
    bool connected = api::global_api_server->is_connected();
    if (this->api_was_connected_ && !connected)
      this->api_drops_ = saturating_inc_(this->api_drops_);
    this->api_was_connected_ = connected;
  }
#endif
}

void BLEDiag::update() {
  uint8_t flags = 0;
  int8_t rssi = RSSI_UNKNOWN;
  uint8_t channel = 0;

#ifdef USE_WIFI
  if (wifi::global_wifi_component != nullptr && wifi::global_wifi_component->is_connected()) {
    flags |= 0x01;
    rssi = wifi::global_wifi_component->wifi_rssi();
    int32_t ch = wifi::global_wifi_component->get_wifi_channel();
    channel = (ch > 0 && ch <= 255) ? static_cast<uint8_t>(ch) : 0;
  }
#endif
#ifdef USE_API
  if (api::global_api_server != nullptr && api::global_api_server->is_connected())
    flags |= 0x02;
#endif

  const uint32_t uptime_s = static_cast<uint32_t>(millis_64() / 1000ULL);
  const uint32_t free_kb = heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024;
  const uint32_t min_free_kb = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024;

  // Reused every update: no heap churn on devices that are already short of memory
  std::vector<uint8_t> &p = this->payload_;
  p.assign(PAYLOAD_SIZE, 0);
  put_le16_(&p[0], this->company_id_);
  p[2] = MAGIC | PROTOCOL_VERSION;
  p[3] = this->device_id_[0];
  p[4] = this->device_id_[1];
  p[5] = this->device_id_[2];
  p[6] = flags;
  p[7] = static_cast<uint8_t>(rssi);
  p[8] = channel;
  put_le16_(&p[9], this->wifi_drops_);
  put_le16_(&p[11], this->api_drops_);
  put_le32_(&p[13], uptime_s);
  p[17] = static_cast<uint8_t>(esp_reset_reason());
  put_le16_(&p[18], free_kb > UINT16_MAX ? UINT16_MAX : free_kb);
  put_le16_(&p[20], min_free_kb > UINT16_MAX ? UINT16_MAX : min_free_kb);

  esp32_ble::global_ble->advertising_set_manufacturer_data(p);

  if (!this->advertising_requested_) {
    // Reference counted: other BLE components keep their own requests.
    esp32_ble::global_ble->advertising_start();
    this->advertising_requested_ = true;
  }

  ESP_LOGV(TAG, "rssi=%d ch=%u wifi_drops=%u api_drops=%u up=%us heap=%uk min=%uk", rssi, channel,
           this->wifi_drops_, this->api_drops_, (unsigned) uptime_s, (unsigned) free_kb, (unsigned) min_free_kb);
}

void BLEDiag::dump_config() {
  ESP_LOGCONFIG(TAG,
                "BLE Diag:\n"
                "  Company ID: 0x%04X\n"
                "  Device ID: %02X%02X%02X\n"
                "  Protocol version: %u",
                this->company_id_, this->device_id_[0], this->device_id_[1], this->device_id_[2], PROTOCOL_VERSION);
  LOG_UPDATE_INTERVAL(this);
}

// After esp32_ble so global_ble exists by the time update() runs
float BLEDiag::get_setup_priority() const { return setup_priority::AFTER_BLUETOOTH; }

void BLEDiag::put_le16_(uint8_t *out, uint16_t value) {
  out[0] = value & 0xFF;
  out[1] = value >> 8;
}

void BLEDiag::put_le32_(uint8_t *out, uint32_t value) {
  out[0] = value & 0xFF;
  out[1] = (value >> 8) & 0xFF;
  out[2] = (value >> 16) & 0xFF;
  out[3] = value >> 24;
}

}  // namespace esphome::ble_diag

#endif  // USE_ESP32
