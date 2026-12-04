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
static constexpr uint8_t INFO_VERSION = 2;
static constexpr uint8_t INFO_EVERY = 5;
/// Name packets (magic 0xB) carry the device's name in up to NAME_PARTS parts of NAME_PART_SIZE bytes, every
/// NAME_EVERY updates, so phones get it without asking (the scan response often doesn't reach distant phones).
static constexpr uint8_t NAME_MAGIC = 0xB0;
static constexpr uint8_t NAME_VERSION = 1;
static constexpr uint8_t NAME_EVERY = 30;
static constexpr size_t NAME_PART_SIZE = 15;
static constexpr uint8_t NAME_PARTS = 2;
/// Crash packets (magic 0xA) say how the device last crashed, every NAME_EVERY updates (half way between
/// name packets), for as long as it's been running since that crash.
static constexpr uint8_t CRASH_MAGIC = 0xA0;
static constexpr uint8_t CRASH_VERSION = 1;
static constexpr size_t CRASH_TASK_SIZE = 9;

/// What the panic handler saves about a crash, for the next start to broadcast. See ble_diag.cpp.
struct CrashRecord {
  uint32_t magic;
  uint8_t kind;   // see PROTOCOL.md: 1 fault, 2 abort, 3 interrupt watchdog, 4 task watchdog, 5 other
  uint8_t core;
  uint8_t cause;  // exccause (Xtensa) or mcause (RISC-V); 255 = none
  uint8_t flags;  // bit 0: it touched memory near address 0 (a null pointer); bit 1: RISC-V chip
  uint32_t pc;
  char task[CRASH_TASK_SIZE];  // not 0-terminated when it fills the space
  uint8_t reserved[3];
  uint32_t magic_end;
};

/// History packets (magic 0xC) carry two of the hourly buckets the device keeps for itself.
static constexpr uint8_t HISTORY_MAGIC = 0xC0;
static constexpr uint8_t HISTORY_VERSION = 1;
static constexpr uint16_t HISTORY_BUCKETS = 168;  // a week of hours
// Only for testing: the app assumes hours, so don't change it on real devices
#ifndef BLE_DIAG_BUCKET_MS
#define BLE_DIAG_BUCKET_MS (3600 * 1000)
#endif
static constexpr uint32_t HISTORY_BUCKET_MS = BLE_DIAG_BUCKET_MS;
static constexpr size_t BUCKET_SIZE = 6;
/// The newest this many buckets (a day) are sent more often than the rest; see build_history_().
static constexpr uint16_t HISTORY_RECENT = 24;

/// One hour of history. Kept in RTC memory so it survives crashes, watchdog restarts and OTA updates.
/// Byte layout: see PROTOCOL.md.
struct HistoryBucket {
  uint8_t avg_rssi;  // -dBm while connected; 0 = never connected that hour
  uint8_t min_rssi;  // -dBm, weakest; 0 = never connected
  uint8_t wifi_up;   // share of the hour on Wi-Fi, 0-200 (half percent)
  uint8_t api_up;    // same for the Home Assistant API; 255 = no API in this config
  uint8_t drops;     // high nibble Wi-Fi drops, low nibble API drops, each saturating at 15
  uint8_t events;    // bit 7 started this hour, bits 4-6 worst main-loop stall level, bits 0-3 reset reason
};
static_assert(sizeof(HistoryBucket) == BUCKET_SIZE, "bucket layout");

/// What survives a soft restart: finished buckets and the one being filled.
struct HistoryState {
  uint32_t magic;
  uint16_t current;  // number of the bucket being filled; counts up, wraps at 65536
  uint16_t filled;   // finished buckets stored, up to HISTORY_BUCKETS
  uint32_t elapsed_ms;
  uint32_t wifi_up_ms;
  uint32_t api_up_ms;
  int32_t rssi_sum;
  uint16_t rssi_count;
  uint8_t rssi_min;  // -dBm, weakest so far; 0 = none
  uint8_t drops;
  uint8_t events;
  uint8_t reserved[3];
  HistoryBucket buckets[HISTORY_BUCKETS];  // bucket n is at n % HISTORY_BUCKETS
  uint32_t magic_end;
};

class BLEDiag : public PollingComponent {
 public:
  void setup() override;
  void loop() override;
  void update() override;
  void dump_config() override;
  float get_setup_priority() const override;

  void set_company_id(uint16_t company_id) { this->company_id_ = company_id; }
  void set_broadcast_interval(uint32_t ms) { this->broadcast_interval_ms_ = ms; }
  void set_history(bool history) { this->history_ = history; }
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
  bool wifi_connected_since_boot_{false};  // the hourly history doesn't count connecting after a restart as off
  bool api_was_connected_{false};
  uint16_t wifi_drops_{0};
  uint16_t api_drops_{0};

  void build_status_();
  void build_info_();
  void build_history_();
  /// Returns how many parts the name takes.
  uint8_t build_name_(uint8_t part);
  uint8_t name_updates_{0};
  void build_crash_();
  bool crashed_{false};  // started after a crash that saved a record, kept in crash_
  CrashRecord crash_{};
  void send_();

  // Hourly history (see HistoryState)
  bool history_{true};
  void history_start_();
  void history_tick_(uint32_t gap_ms, bool wifi, bool api);
  void history_close_bucket_();
  HistoryBucket history_current_() const;
  uint16_t recent_offset_{0};
  uint16_t sweep_offset_{0};
  bool sweep_turn_{false};
  bool history_turn_{false};

  // Connected time since boot, for the info packet
  uint64_t up_ms_{0};
  uint64_t wifi_up_ms_{0};
  uint64_t api_up_ms_{0};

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
