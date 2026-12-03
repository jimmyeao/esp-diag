#pragma once

#include <vector>

#include "esphome/core/component.h"
#include "esphome/core/preferences.h"

#ifdef USE_ESP32

#ifdef USE_BLE_DIAG_OWN_ADVERTISING
#include <esp_gap_ble_api.h>
#endif

namespace esphome::ble_diag {

/// Payload format version; bump when fields change meaning. See PROTOCOL.md.
static constexpr uint8_t PROTOCOL_VERSION = 1;
static constexpr uint8_t MAGIC = 0xE0;
static constexpr size_t PAYLOAD_SIZE = 22;
/// Every INFO_EVERY-th update sends the info packet (magic 0xD) instead of the status packet.
static constexpr uint8_t INFO_MAGIC = 0xD0;
static constexpr uint8_t INFO_VERSION = 1;
static constexpr uint8_t INFO_EVERY = 5;

class BLEDiag : public PollingComponent {
 public:
  void setup() override;
  void loop() override;
  void update() override;
  void dump_config() override;
  float get_setup_priority() const override;

  void set_company_id(uint16_t company_id) { this->company_id_ = company_id; }
  void set_broadcast_interval(uint32_t ms) { this->broadcast_interval_ms_ = ms; }
  void set_esphome_version(uint8_t year, uint8_t month, uint8_t patch) {
    this->esphome_version_[0] = year;
    this->esphome_version_[1] = month;
    this->esphome_version_[2] = patch;
  }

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

  void build_status_();
  void build_info_();

  // For the info packet
  uint8_t esphome_version_[3]{};  // year - 2000, month, patch; 0s if unknown
  ESPPreferenceObject boots_pref_;
  uint16_t boots_{0};
  uint8_t bssid_[3]{};  // last 3 bytes of the access point's address, 0s when not connected
  uint16_t ap_changes_{0};
  uint32_t last_loop_ms_{0};
  uint32_t max_loop_ms_{0};  // longest gap between two loops since the last info packet
  uint8_t updates_{0};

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
