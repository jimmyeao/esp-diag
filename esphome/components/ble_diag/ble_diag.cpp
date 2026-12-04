#include "ble_diag.h"

#ifdef USE_ESP32

#include <algorithm>
#include <cinttypes>
#include <cstring>
#include <vector>

#include <esp_attr.h>
#include <esp_heap_caps.h>
#include <esp_private/panic_internal.h>
#include <esp_private/system_internal.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#if CONFIG_IDF_TARGET_ARCH_XTENSA
#include <xtensa_context.h>
#elif CONFIG_IDF_TARGET_ARCH_RISCV
#include <riscv/rvruntime-frames.h>
#endif

#include "esphome/components/esp32_ble/ble.h"
#include "esphome/core/application.h"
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

// Survives soft restarts (crashes, watchdogs, OTA), not power cuts. Checked by its magic numbers at boot;
// the low byte is the layout version, so firmware with a different layout starts afresh.
static constexpr uint32_t HISTORY_STATE_MAGIC = 0xB1D1A601;
static RTC_NOINIT_ATTR HistoryState rtc_history;
// Bucket numbers wrap here rather than at 65536, so number % HISTORY_BUCKETS stays in step with the ring.
static constexpr uint32_t HISTORY_NUMBER_WRAP = HISTORY_BUCKETS * (65536 / HISTORY_BUCKETS);

// Written by the panic handler (see record_crash() below), read at the next start. Survives soft restarts only.
static constexpr uint32_t CRASH_RECORD_MAGIC = 0xB1DCA501;
static RTC_NOINIT_ATTR CrashRecord rtc_crash;

static uint8_t nibble_inc(uint8_t drops, bool high) {
  const uint8_t n = high ? drops >> 4 : drops & 0x0F;
  if (n == 15)
    return drops;
  return high ? drops + 0x10 : drops + 1;
}

static uint8_t stall_level(uint32_t gap_ms) {
  if (gap_ms >= 5000)
    return 5;
  if (gap_ms >= 2000)
    return 4;
  if (gap_ms >= 1000)
    return 3;
  if (gap_ms >= 500)
    return 2;
  return gap_ms >= 250 ? 1 : 0;
}

void BLEDiag::setup() {
  uint8_t mac[6];
  get_mac_address_raw(mac);
  this->device_id_[0] = mac[3];
  this->device_id_[1] = mac[4];
  this->device_id_[2] = mac[5];

  // Count restarts across power cycles. One flash write per boot, saved straight away so a device
  // that crashes soon after starting still counts.
  this->boots_pref_ = global_preferences->make_preference<uint32_t>(fnv1_hash("ble_diag_boots"), true);
  uint32_t boots = 0;
  this->boots_pref_.load(&boots);
  if (boots < UINT16_MAX)
    boots++;
  this->boots_ = boots;
  this->boots_pref_.save(&boots);
  global_preferences->sync();

  if (this->history_)
    this->history_start_();

  // A record from the panic handler only counts if this start was that crash; then it's used up
  const esp_reset_reason_t reason = esp_reset_reason();
  const bool crash_start = reason == ESP_RST_PANIC || reason == ESP_RST_INT_WDT || reason == ESP_RST_TASK_WDT ||
                           reason == ESP_RST_WDT || reason == ESP_RST_CPU_LOCKUP;
  if (crash_start && rtc_crash.magic == CRASH_RECORD_MAGIC && rtc_crash.magic_end == CRASH_RECORD_MAGIC) {
    this->crashed_ = true;
    this->crash_ = rtc_crash;
    ESP_LOGW(TAG, "Last crash: kind %u, cause %u, at 0x%08" PRIX32 " in task %.*s", this->crash_.kind,
             this->crash_.cause, this->crash_.pc, (int) CRASH_TASK_SIZE, this->crash_.task);
  }
  rtc_crash.magic = 0;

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
  // How long since this ran last: everything else in the main loop ran in between. A long gap means
  // some component is blocking, which is what leads to task watchdog restarts.
  const uint32_t now = millis();
  uint32_t gap = 0;
  if (this->last_loop_ms_ != 0) {
    gap = now - this->last_loop_ms_;
    if (gap > this->max_loop_ms_)
      this->max_loop_ms_ = gap;
  }
  this->last_loop_ms_ = now;
  bool wifi_now = false, api_now = false;

  // Count falling edges. Cheap enough to poll every loop, and needs no wifi:/api: triggers in YAML.
#ifdef USE_WIFI
  if (wifi::global_wifi_component != nullptr) {
    bool connected = wifi::global_wifi_component->is_connected();
    if (this->wifi_was_connected_ && !connected) {
      this->wifi_drops_ = saturating_inc_(this->wifi_drops_);
      if (this->history_)
        rtc_history.drops = nibble_inc(rtc_history.drops, true);
    }
    this->wifi_was_connected_ = connected;
    wifi_now = connected;
    if (connected)
      this->wifi_connected_since_boot_ = true;
  }
#endif
#ifdef USE_API
  if (api::global_api_server != nullptr) {
    bool connected = api::global_api_server->is_connected();
    if (this->api_was_connected_ && !connected) {
      this->api_drops_ = saturating_inc_(this->api_drops_);
      if (this->history_)
        rtc_history.drops = nibble_inc(rtc_history.drops, false);
    }
    this->api_was_connected_ = connected;
    api_now = connected;
  }
#endif

  // Connected time, since boot (info packet) and per hour (history)
  this->up_ms_ += gap;
  if (wifi_now)
    this->wifi_up_ms_ += gap;
  if (api_now)
    this->api_up_ms_ += gap;
  if (this->history_) {
    // Connecting after a restart (an update, say) is starting up, not dropping off: up to two minutes of it
    // count as on Wi-Fi in the hourly history. The info packet's share since boot still counts it.
    const bool starting = !this->wifi_connected_since_boot_ && now < 120000;
    this->history_tick_(gap, wifi_now || starting, api_now);
  }
}

void BLEDiag::update() {
#ifdef USE_WIFI
  // Which access point it's on. Checked here, not in loop(): asking the Wi-Fi driver isn't free.
  uint8_t bssid[3]{};
  if (wifi::global_wifi_component != nullptr && wifi::global_wifi_component->is_connected()) {
    wifi::bssid_t full = wifi::global_wifi_component->wifi_bssid();
    bssid[0] = full[3];
    bssid[1] = full[4];
    bssid[2] = full[5];
  }
  const bool now_on = bssid[0] | bssid[1] | bssid[2];
  const bool was_on = this->bssid_[0] | this->bssid_[1] | this->bssid_[2];
  if (now_on) {
    if (was_on && memcmp(bssid, this->bssid_, 3) != 0)
      this->ap_changes_ = saturating_inc_(this->ap_changes_);
    memcpy(this->bssid_, bssid, 3);  // keep the last one while disconnected, to spot a switch on reconnect
  }
#endif

#ifdef USE_WIFI
  // Signal for this hour's history: sampled once an update, which is plenty for an hourly average
  if (this->history_ && wifi::global_wifi_component != nullptr && wifi::global_wifi_component->is_connected()) {
    const int rssi = wifi::global_wifi_component->wifi_rssi();
    if (rssi < 0 && rssi > RSSI_UNKNOWN) {
      const uint8_t level = static_cast<uint8_t>(-rssi);
      rtc_history.rssi_sum += level;
      rtc_history.rssi_count++;
      if (level > rtc_history.rssi_min)
        rtc_history.rssi_min = level;
    }
  }
#endif

  // History packets share the airtime with status packets. When there's time for two broadcasts per update,
  // the history packet goes out half way through; otherwise every other update sends one instead.
  const bool split = this->history_ && this->broadcast_interval_ms_ * 2 <= this->get_update_interval();
  if (this->history_ && !split) {
    this->history_turn_ = !this->history_turn_;
    if (this->history_turn_) {
      this->build_history_();
      this->send_();
      return;
    }
  }

  // The name now and then, in place of a status packet: two parts in a row, every NAME_EVERY updates
  this->name_updates_++;
  if (this->name_updates_ >= NAME_EVERY) {
    const uint8_t part = this->name_updates_ - NAME_EVERY;
    if (part + 1 >= this->build_name_(part))
      this->name_updates_ = 0;
  } else if (this->crashed_ && this->name_updates_ == NAME_EVERY / 2) {
    this->build_crash_();
  } else if (++this->updates_ >= INFO_EVERY) {
    this->updates_ = 0;
    this->build_info_();
  } else {
    this->build_status_();
  }
  this->send_();

  if (split) {
    this->set_timeout("history", this->broadcast_interval_ms_, [this]() {
      this->build_history_();
      this->send_();
    });
  }
}

uint8_t BLEDiag::build_name_(uint8_t part) {
  // The friendly name if there is one ("Garage Door"), else the node name ("garage-door")
  const StringRef &friendly = App.get_friendly_name();
  const StringRef &name = friendly.empty() ? App.get_name() : friendly;
  size_t len = std::min(name.size(), NAME_PART_SIZE * NAME_PARTS);
  // Don't cut a UTF-8 character in half
  while (len > 0 && len < name.size() && (static_cast<uint8_t>(name.c_str()[len]) & 0xC0) == 0x80)
    len--;
  const uint8_t parts = len <= NAME_PART_SIZE ? 1 : 2;

  std::vector<uint8_t> &p = this->payload_;
  p.assign(PAYLOAD_SIZE, 0);
  put_le16_(&p[0], this->company_id_);
  p[2] = NAME_MAGIC | NAME_VERSION;
  p[3] = this->device_id_[0];
  p[4] = this->device_id_[1];
  p[5] = this->device_id_[2];
  part = part % parts;
  p[6] = static_cast<uint8_t>(part << 4 | parts);
  const size_t start = part * NAME_PART_SIZE;
  if (start < len)
    memcpy(&p[7], name.c_str() + start, std::min(NAME_PART_SIZE, len - start));
  return parts;
}

void BLEDiag::build_crash_() {
  std::vector<uint8_t> &p = this->payload_;
  p.assign(PAYLOAD_SIZE, 0);
  put_le16_(&p[0], this->company_id_);
  p[2] = CRASH_MAGIC | CRASH_VERSION;
  p[3] = this->device_id_[0];
  p[4] = this->device_id_[1];
  p[5] = this->device_id_[2];
  p[6] = static_cast<uint8_t>(this->crash_.kind << 4 | (this->crash_.core & 0x0F));
  p[7] = this->crash_.cause;
  put_le32_(&p[8], this->crash_.pc);
  p[12] = this->crash_.flags;
  memcpy(&p[13], this->crash_.task, CRASH_TASK_SIZE);
}

void BLEDiag::send_() {
#ifdef USE_BLE_DIAG_OWN_ADVERTISING
  this->broadcast_();
#else
  esp32_ble::global_ble->advertising_set_manufacturer_data(this->payload_);

  if (!this->advertising_requested_) {
    // Reference counted: other BLE components keep their own requests.
    esp32_ble::global_ble->advertising_start();
    this->advertising_requested_ = true;
  }
#endif
}

void BLEDiag::history_start_() {
  HistoryState &h = rtc_history;
  const esp_reset_reason_t reason = esp_reset_reason();
  const bool valid = h.magic == HISTORY_STATE_MAGIC && h.magic_end == HISTORY_STATE_MAGIC &&
                     h.filled <= HISTORY_BUCKETS && h.current < HISTORY_NUMBER_WRAP &&
                     h.elapsed_ms <= HISTORY_BUCKET_MS;
  // RTC memory holds garbage after a power cut, which the magic numbers almost always catch. Power-on
  // resets clear it anyway, to be sure.
  if (!valid || reason == ESP_RST_POWERON) {
    memset(&h, 0, sizeof(h));
    h.magic = HISTORY_STATE_MAGIC;
    h.magic_end = HISTORY_STATE_MAGIC;
    ESP_LOGD(TAG, "History: starting afresh");
  } else {
    ESP_LOGD(TAG, "History: kept %u hours across the restart", h.filled);
  }
  // Mark the start in this hour, with the latest reason if it restarted more than once
  h.events = (h.events & 0x70) | 0x80 | (static_cast<uint8_t>(reason) & 0x0F);
}

void BLEDiag::history_tick_(uint32_t gap_ms, bool wifi, bool api) {
  HistoryState &h = rtc_history;
  h.elapsed_ms += gap_ms;
  if (wifi)
    h.wifi_up_ms += gap_ms;
  if (api)
    h.api_up_ms += gap_ms;
  const uint8_t stall = stall_level(gap_ms);
  if (stall > ((h.events >> 4) & 0x07))
    h.events = (h.events & 0x8F) | (stall << 4);
  if (h.elapsed_ms >= HISTORY_BUCKET_MS)
    this->history_close_bucket_();
}

HistoryBucket BLEDiag::history_current_() const {
  const HistoryState &h = rtc_history;
  HistoryBucket b{};
  b.avg_rssi = h.rssi_count == 0 ? 0 : static_cast<uint8_t>((h.rssi_sum + h.rssi_count / 2) / h.rssi_count);
  b.min_rssi = h.rssi_min;
  auto share = [&h](uint32_t up_ms) -> uint8_t {
    if (h.elapsed_ms == 0)
      return 0;
    const uint64_t v = static_cast<uint64_t>(up_ms) * 200 / h.elapsed_ms;
    return v > 200 ? 200 : static_cast<uint8_t>(v);
  };
#ifdef USE_WIFI
  b.wifi_up = share(h.wifi_up_ms);
#else
  b.wifi_up = 255;  // no Wi-Fi (Ethernet, say): nothing to say about it
#endif
#ifdef USE_API
  b.api_up = share(h.api_up_ms);
#else
  b.api_up = 255;
#endif
  b.drops = h.drops;
  b.events = h.events;
  return b;
}

void BLEDiag::history_close_bucket_() {
  HistoryState &h = rtc_history;
  h.buckets[h.current % HISTORY_BUCKETS] = this->history_current_();
  h.current = (h.current + 1) % HISTORY_NUMBER_WRAP;
  if (h.filled < HISTORY_BUCKETS)
    h.filled++;
  h.elapsed_ms = 0;
  h.wifi_up_ms = 0;
  h.api_up_ms = 0;
  h.rssi_sum = 0;
  h.rssi_count = 0;
  h.rssi_min = 0;
  h.drops = 0;
  h.events = 0;
}

void BLEDiag::build_history_() {
  const HistoryState &h = rtc_history;
  // Offset 0 is the hour being filled, 1 the hour before, and so on back to `filled`. Turns alternate between
  // the last day, so a phone that was away overnight catches up within half a minute, and the whole week.
  const uint16_t last = h.filled;
  uint16_t &cursor = this->sweep_turn_ ? this->sweep_offset_ : this->recent_offset_;
  const uint16_t limit = this->sweep_turn_ ? last : std::min<uint16_t>(last, HISTORY_RECENT - 1);
  if (cursor > limit)
    cursor = 0;
  const uint16_t offset = cursor;
  cursor += 2;
  this->sweep_turn_ = !this->sweep_turn_;

  std::vector<uint8_t> &p = this->payload_;
  p.assign(PAYLOAD_SIZE, 0);
  put_le16_(&p[0], this->company_id_);
  p[2] = HISTORY_MAGIC | HISTORY_VERSION;
  p[3] = this->device_id_[0];
  p[4] = this->device_id_[1];
  p[5] = this->device_id_[2];
  put_le16_(&p[6], h.current);
  const uint32_t age = h.elapsed_ms / 16000;  // in 16 s units: an hour is 225
  p[8] = age > 255 ? 255 : static_cast<uint8_t>(age);
  p[9] = static_cast<uint8_t>(offset);
  for (uint16_t i = 0; i < 2; i++) {
    const uint16_t off = offset + i;
    HistoryBucket b;
    if (off == 0) {
      b = this->history_current_();
    } else if (off <= last) {
      b = h.buckets[(h.current + HISTORY_NUMBER_WRAP - off) % HISTORY_NUMBER_WRAP % HISTORY_BUCKETS];
    } else {
      memset(&b, 0xFF, sizeof(b));  // nothing stored this far back
    }
    memcpy(&p[10 + i * BUCKET_SIZE], &b, BUCKET_SIZE);
  }
  ESP_LOGV(TAG, "history: bucket %u offset %u of %u", h.current, offset, last);
}

void BLEDiag::build_status_() {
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
  // Its fallback hotspot is up: the app can tell people to join it and fix the Wi-Fi settings
  if (wifi::global_wifi_component != nullptr && wifi::global_wifi_component->is_ap_active())
    flags |= 0x04;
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

  ESP_LOGV(TAG, "rssi=%d ch=%u wifi_drops=%u api_drops=%u up=%us heap=%uk min=%uk", rssi, channel,
           this->wifi_drops_, this->api_drops_, (unsigned) uptime_s, (unsigned) free_kb, (unsigned) min_free_kb);
}

void BLEDiag::build_info_() {
  // Things that change rarely, so they don't need to go out every second. See PROTOCOL.md.
  std::vector<uint8_t> &p = this->payload_;
  p.assign(PAYLOAD_SIZE, 0);
  put_le16_(&p[0], this->company_id_);
  p[2] = INFO_MAGIC | INFO_VERSION;
  p[3] = this->device_id_[0];
  p[4] = this->device_id_[1];
  p[5] = this->device_id_[2];
#ifdef USE_WIFI
  const bool connected = wifi::global_wifi_component != nullptr && wifi::global_wifi_component->is_connected();
#else
  const bool connected = false;
#endif
  if (connected)
    memcpy(&p[6], this->bssid_, 3);
  p[9] = this->esphome_version_[0];
  p[10] = this->esphome_version_[1];
  p[11] = this->esphome_version_[2];
  put_le16_(&p[12], this->boots_);
  put_le16_(&p[14], this->max_loop_ms_ > UINT16_MAX ? UINT16_MAX : this->max_loop_ms_);
  put_le16_(&p[16], this->ap_changes_);
  // Share of the time since boot spent connected, in tenths of a percent; 0xFFFF = unknown
  auto permille = [this](uint64_t up_ms) -> uint16_t {
    return this->up_ms_ == 0 ? 0xFFFF : static_cast<uint16_t>(up_ms * 1000 / this->up_ms_);
  };
  put_le16_(&p[18], permille(this->wifi_up_ms_));
#ifdef USE_API
  put_le16_(&p[20], permille(this->api_up_ms_));
#else
  put_le16_(&p[20], 0xFFFF);
#endif
  this->max_loop_ms_ = 0;

  ESP_LOGV(TAG, "info: ap=%02X%02X%02X boots=%u loop_max=%ums ap_changes=%u", p[6], p[7], p[8], this->boots_,
           (unsigned) (p[14] | p[15] << 8), this->ap_changes_);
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
                "  Protocol version: %u\n"
                "  History: %s",
                this->company_id_, this->device_id_[0], this->device_id_[1], this->device_id_[2], PROTOCOL_VERSION,
                this->history_ ? "hourly, kept for a week across restarts" : "off");
  if (HISTORY_BUCKET_MS != 3600 * 1000)
    ESP_LOGW(TAG, "  History buckets are %us long, for testing; the app expects an hour", (unsigned) (HISTORY_BUCKET_MS / 1000));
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

// Crash details. ESP-IDF's panic handler fills in a panic_info_t, from panic_arch_fill_info() for CPU exceptions
// or panic_soc_fill_info() for watchdogs and other chip-level faults. Both are wrapped (see __init__.py) to keep
// what it found, plus the task that was running, in RTC memory for the next start. ESPHome's own crash handler
// wraps esp_panic_handler(), so this stays out of its way. Runs in the panic handler: no flash, no logging.
extern "C" {
extern bool g_panic_abort;
extern char *g_panic_abort_details;
}

namespace esphome::ble_diag {

static uint32_t IRAM_ATTR parse_abort_pc(const char *details) {
  // "abort() was called at PC 0x400d1234 on core 1": the caller is more use than abort() itself
  if (details == nullptr)
    return 0;
  for (const char *c = details; c[0] != 0; c++) {
    if (c[0] == '0' && c[1] == 'x') {
      uint32_t pc = 0;
      for (c += 2;; c++) {
        const char h = *c;
        if (h >= '0' && h <= '9') {
          pc = pc << 4 | (h - '0');
        } else if (h >= 'a' && h <= 'f') {
          pc = pc << 4 | (h - 'a' + 10);
        } else if (h >= 'A' && h <= 'F') {
          pc = pc << 4 | (h - 'A' + 10);
        } else {
          return pc;
        }
      }
    }
  }
  return 0;
}

static void IRAM_ATTR record_crash(void *frame, panic_info_t *info) {
  CrashRecord &r = rtc_crash;
  r.magic = 0;
  r.core = static_cast<uint8_t>(info->core);
  r.pc = reinterpret_cast<uint32_t>(info->addr);
  r.cause = 255;
#if CONFIG_IDF_TARGET_ARCH_RISCV
  r.flags = 0x02;  // the cause is RISC-V's mcause, not Xtensa's EXCCAUSE
#else
  r.flags = 0;
#endif
  if (g_panic_abort) {
    // The task watchdog aborts on the core that's stuck, and leaves a hint for the reset reason
    r.kind = esp_reset_reason_get_hint() == ESP_RST_TASK_WDT ? 4 : 2;
    if (r.kind == 2) {
      const uint32_t caller = parse_abort_pc(g_panic_abort_details);
      if (caller != 0)
        r.pc = caller;
    }
  } else {
    switch (info->exception) {
      case PANIC_EXCEPTION_FAULT:
        r.kind = info->pseudo_excause ? 5 : 1;
        break;
      case PANIC_EXCEPTION_ABORT:
        r.kind = 2;
        break;
      case PANIC_EXCEPTION_IWDT:
        r.kind = 3;
        break;
      case PANIC_EXCEPTION_TWDT:
        r.kind = 4;
        break;
      default:
        r.kind = 5;
        break;
    }
    if (r.kind == 1 && frame != nullptr) {
#if CONFIG_IDF_TARGET_ARCH_XTENSA
      const XtExcFrame *f = static_cast<const XtExcFrame *>(frame);
      r.cause = static_cast<uint8_t>(f->exccause);
      // LoadProhibited, StoreProhibited
      if ((f->exccause == 28 || f->exccause == 29) && f->excvaddr < 0x1000)
        r.flags |= 0x01;
#elif CONFIG_IDF_TARGET_ARCH_RISCV
      const RvExcFrame *f = static_cast<const RvExcFrame *>(frame);
      r.cause = static_cast<uint8_t>(f->mcause & 0xFF);
      // Load and store access faults
      if ((f->mcause == 5 || f->mcause == 7) && f->mtval < 0x1000)
        r.flags |= 0x01;
#endif
    }
  }
  memset(r.task, 0, CRASH_TASK_SIZE);
  TaskHandle_t task = xTaskGetCurrentTaskHandleForCore(info->core);
  const char *name = task != nullptr ? pcTaskGetName(task) : nullptr;
  for (size_t i = 0; name != nullptr && i < CRASH_TASK_SIZE && name[i] != 0; i++)
    r.task[i] = name[i];
  r.magic = CRASH_RECORD_MAGIC;
  r.magic_end = CRASH_RECORD_MAGIC;
}

}  // namespace esphome::ble_diag

extern "C" {
void __real_panic_arch_fill_info(void *frame, panic_info_t *info);
void __real_panic_soc_fill_info(void *frame, panic_info_t *info);

void IRAM_ATTR __wrap_panic_arch_fill_info(void *frame, panic_info_t *info) {
  __real_panic_arch_fill_info(frame, info);
  esphome::ble_diag::record_crash(frame, info);
}

void IRAM_ATTR __wrap_panic_soc_fill_info(void *frame, panic_info_t *info) {
  __real_panic_soc_fill_info(frame, info);
  esphome::ble_diag::record_crash(frame, info);
}
}

#endif  // USE_ESP32
