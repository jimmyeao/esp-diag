#pragma once

#include <vector>

#include "esphome/core/component.h"

#ifdef USE_ESP32

#ifdef USE_BLE_DIAG_OWN_ADVERTISING
#include <esp_gap_ble_api.h>
#endif

namespace esphome::ble_diag {

/// Payload format version; bump when fields change meaning. See PROTOCOL.md.
static constexpr uint8_t PROTOCOL_VERSION = 1;
static constexpr uint8_t MAGIC = 0xE0;
static constexpr size_t PAYLOAD_SIZE = 22;

class BLEDiag : public PollingComponent {
 public:
  void setup() override;
  void loop() override;
  void update() override;
  void dump_config() override;
  float get_setup_priority() const override;

  void set_company_id(uint16_t company_id) { this->company_id_ = company_id; }
  void set_broadcast_interval(uint32_t ms) { this->broadcast_interval_ms_ = ms; }

#ifdef USE_BLE_DIAG_OWN_ADVERTISING
  void gap_event_handler(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param);
#endif

 protected:
  static void put_le16_(uint8_t *out, uint16_t value);
  static void put_le32_(uint8_t *out, uint32_t value);
  static uint16_t saturating_inc_(uint16_t value) { return value == UINT16_MAX ? value : value + 1; }

  uint16_t company_id_{0xFFFF};
  uint8_t device_id_[3]{};

  // Edge detection for drop counters, polled from loop()
  bool wifi_was_connected_{false};
  bool api_was_connected_{false};
  uint16_t wifi_drops_{0};
  uint16_t api_drops_{0};

  uint32_t broadcast_interval_ms_{500};
  std::vector<uint8_t> payload_;

#ifdef USE_BLE_DIAG_OWN_ADVERTISING
  // Nothing else on the device advertises, so ble_diag runs advertising itself: slowly, and
  // scannable but not connectable. See broadcast_() in ble_diag.cpp.
  void broadcast_();
  esp_ble_adv_params_t adv_params_{};
  bool adv_started_{false};
  bool adv_start_pending_{false};
#else
  // Sharing esp32_ble's advertising with other components (Improv, a BLE server, a beacon)
  bool advertising_requested_{false};
#endif
};

}  // namespace esphome::ble_diag

#endif  // USE_ESP32
