#include "ble_diag.h"

#ifdef USE_ESP32

#include <algorithm>
#include <cstring>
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

#ifdef USE_BLE_DIAG_OWN_ADVERTISING
  // In units of 0.625 ms, within what Bluetooth allows (20 ms to 10.24 s)
  uint32_t units = this->broadcast_interval_ms_ * 8 / 5;
  units = units < 0x20 ? 0x20 : (units > 0x4000 ? 0x4000 : units);
  this->adv_params_.adv_int_min = static_cast<uint16_t>(units);
  this->adv_params_.adv_int_max = static_cast<uint16_t>(units);
  // Scannable so phones can ask for the name, but not connectable: nothing to connect to
  this->adv_params_.adv_type = ADV_TYPE_SCAN_IND;
  this->adv_params_.own_addr_type = BLE_ADDR_TYPE_PUBLIC;
  this->adv_params_.peer_addr_type = BLE_ADDR_TYPE_PUBLIC;
  this->adv_params_.channel_map = ADV_CHNL_ALL;
  this->adv_params_.adv_filter_policy = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY;
#endif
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

#ifdef USE_BLE_DIAG_OWN_ADVERTISING
  this->broadcast_();
#else
  esp32_ble::global_ble->advertising_set_manufacturer_data(p);

  if (!this->advertising_requested_) {
    // Reference counted: other BLE components keep their own requests.
    esp32_ble::global_ble->advertising_start();
    this->advertising_requested_ = true;
  }
#endif

  ESP_LOGV(TAG, "rssi=%d ch=%u wifi_drops=%u api_drops=%u up=%us heap=%uk min=%uk", rssi, channel,
           this->wifi_drops_, this->api_drops_, (unsigned) uptime_s, (unsigned) free_kb, (unsigned) min_free_kb);
}

#ifdef USE_BLE_DIAG_OWN_ADVERTISING
// ESPHome's shared advertising sends every 20-40 ms and is connectable, which is right for a BLE
// server but costs a device that only broadcasts about 5% of its radio time, shared with Wi-Fi, and
// crowds the three advertising channels when there are dozens of devices. So when nothing else on
// the device advertises, ble_diag advertises by itself, every broadcast_interval.
void BLEDiag::broadcast_() {
  if (esp32_ble::global_ble == nullptr || !esp32_ble::global_ble->is_active()) {
    // Off, or being switched off: advertising stops with the stack, so start again when it's back
    this->adv_started_ = false;
    this->adv_start_pending_ = false;
    return;
  }

  // Flags, then the reading as manufacturer data (company ID first, as in payload_)
  uint8_t adv[3 + 2 + PAYLOAD_SIZE];
  adv[0] = 0x02;
  adv[1] = ESP_BLE_AD_TYPE_FLAG;
  adv[2] = ESP_BLE_ADV_FLAG_GEN_DISC | ESP_BLE_ADV_FLAG_BREDR_NOT_SPT;
  adv[3] = 1 + PAYLOAD_SIZE;
  adv[4] = ESP_BLE_AD_MANUFACTURER_SPECIFIC_TYPE;
  memcpy(&adv[5], this->payload_.data(), PAYLOAD_SIZE);

  if (!this->adv_started_) {
    // The name goes in the scan response, so phones can still show it
    char name_buffer[esp32_ble::ESP32BLE::DEVICE_NAME_BUFFER_SIZE];
    const char *name = esp32_ble::global_ble->device_name(name_buffer);
    size_t len = std::min(strlen(name), esp32_ble::ESP32BLE::DEVICE_NAME_BUFFER_SIZE - 1);
    uint8_t rsp[2 + esp32_ble::ESP32BLE::DEVICE_NAME_BUFFER_SIZE];
    rsp[0] = 1 + len;
    rsp[1] = ESP_BLE_AD_TYPE_NAME_CMPL;
    memcpy(&rsp[2], name, len);
    esp_err_t err = esp_ble_gap_config_scan_rsp_data_raw(rsp, 2 + len);
    if (err != ESP_OK)
      ESP_LOGW(TAG, "Couldn't set the scan response: %s", esp_err_to_name(err));
  }

  // Changing the data doesn't interrupt advertising once it's running
  esp_err_t err = esp_ble_gap_config_adv_data_raw(adv, sizeof(adv));
  if (err != ESP_OK)
    ESP_LOGW(TAG, "Couldn't set the advertisement: %s", esp_err_to_name(err));
}

void BLEDiag::gap_event_handler(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param) {
  switch (event) {
    case ESP_GAP_BLE_ADV_DATA_RAW_SET_COMPLETE_EVT:
      if (!this->adv_started_ && !this->adv_start_pending_) {
        esp_err_t err = esp_ble_gap_start_advertising(&this->adv_params_);
        if (err == ESP_OK) {
          this->adv_start_pending_ = true;
        } else {
          ESP_LOGW(TAG, "Couldn't start advertising: %s", esp_err_to_name(err));
        }
      }
      break;
    case ESP_GAP_BLE_ADV_START_COMPLETE_EVT:
      this->adv_start_pending_ = false;
      if (param != nullptr && param->adv_start_cmpl.status == ESP_BT_STATUS_SUCCESS) {
        this->adv_started_ = true;
        ESP_LOGD(TAG, "Broadcasting every %ums", (unsigned) this->broadcast_interval_ms_);
      } else {
        ESP_LOGW(TAG, "Advertising didn't start; will retry");  // on the next update
      }
      break;
    default:
      break;
  }
}
#endif

void BLEDiag::dump_config() {
  ESP_LOGCONFIG(TAG,
                "BLE Diag:\n"
                "  Company ID: 0x%04X\n"
                "  Device ID: %02X%02X%02X\n"
                "  Protocol version: %u",
                this->company_id_, this->device_id_[0], this->device_id_[1], this->device_id_[2], PROTOCOL_VERSION);
#ifdef USE_BLE_DIAG_OWN_ADVERTISING
  ESP_LOGCONFIG(TAG, "  Broadcast interval: %ums (scannable, not connectable)", (unsigned) this->broadcast_interval_ms_);
#else
  ESP_LOGCONFIG(TAG, "  Broadcasts: shared with other BLE components (ESPHome's default timing)");
#endif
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
