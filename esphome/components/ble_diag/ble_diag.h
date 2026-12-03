#pragma once

#include <vector>

#include "esphome/core/component.h"

#ifdef USE_ESP32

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

  bool advertising_requested_{false};
  std::vector<uint8_t> payload_;
};

}  // namespace esphome::ble_diag

#endif  // USE_ESP32
