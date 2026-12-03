# ESPHome BLE Diag broadcast format

The device puts its health numbers in the **manufacturer-specific data** of its
normal BLE advertisement. A phone only has to scan: no pairing, no connection.

## Packet budget

A legacy BLE advertisement holds 31 bytes. ESPHome already uses 3 for flags,
and may use 4 more for "appearance" if `esp32_ble_server` is in the config.
The manufacturer data block costs 2 bytes of header plus its payload, so the
payload is kept to **22 bytes**. That leaves 31 - 3 - 4 - 2 - 22 = 0 spare bytes
in the worst case. The device name goes in the scan response, which iOS reads
automatically.

## Layout (all multi-byte values little-endian)

| Offset | Size | Field            | Notes |
|-------:|-----:|------------------|-------|
| 0      | 2    | company_id       | `0xFFFF` by default (Bluetooth SIG "testing" ID). Configurable. |
| 2      | 1    | magic_version    | High nibble `0xE` = magic, low nibble = version. v1 → `0xE1`. |
| 3      | 3    | device_id        | Last 3 bytes of the Wi-Fi MAC. iOS hides BLE MACs, so this is how the app tells devices apart and matches them to Home Assistant. |
| 6      | 1    | flags            | bit0 Wi-Fi connected · bit1 Home Assistant API client connected · bits 2-7 reserved (0) |
| 7      | 1    | wifi_rssi        | int8 dBm. `-127` = not connected / unknown. |
| 8      | 1    | wifi_channel     | uint8. `0` = unknown. |
| 9      | 2    | wifi_drops       | uint16. Wi-Fi disconnects since boot (saturates at 65535). |
| 11     | 2    | api_drops        | uint16. Times the last Home Assistant API client went away since boot. |
| 13     | 4    | uptime_s         | uint32. Seconds since boot. |
| 17     | 1    | reset_reason     | ESP-IDF `esp_reset_reason_t` (see below). |
| 18     | 2    | free_heap_kb     | uint16. Free internal RAM now, in KiB. |
| 20     | 2    | min_free_heap_kb | uint16. Lowest free internal RAM since boot, in KiB. Falling over time hints at a leak. |

Total: **22 bytes**.

Decoders must accept packets **longer** than 22 bytes (future versions append
fields) and reject anything shorter, or with a different magic nibble.

## Info packet

Every fifth update the device sends an **info packet** in place of the status packet above. It holds
things that rarely change. It has its own magic nibble, `0xD`, so decoders that only know the status
packet ignore it. With the default 1 s update, it goes out every 5 s.

| Offset | Size | Field            | Notes |
|-------:|-----:|------------------|-------|
| 0      | 2    | company_id       | As in the status packet. |
| 2      | 1    | magic_version    | High nibble `0xD`, low nibble = info version. v1 → `0xD1`. |
| 3      | 3    | device_id        | As in the status packet. |
| 6      | 3    | access_point     | Last 3 bytes of the Wi-Fi access point's address (BSSID). All `0` when not connected. On a mesh network this says which node the device is on. |
| 9      | 3    | esphome_version  | Year − 2000, month, patch: `26 11 2` is ESPHome 2026.11.2. All `0` if unknown. |
| 12     | 2    | boots            | uint16. Times the device has started since `ble_diag` was installed, kept across power cuts. |
| 14     | 2    | max_loop_ms      | uint16. Longest time ESPHome's main loop took to come round, since the last info packet. Around 16 ms is idle; hundreds mean a component is blocking, which leads to task watchdog restarts. |
| 16     | 2    | ap_changes       | uint16. Times it moved to a different access point since boot. |
| 18     | 4    | reserved         | `0`. |

Decoders must accept longer info packets too, and reject shorter ones.

## Reset reasons (`esp_reset_reason_t`)

| Value | Meaning | What it usually tells you |
|------:|---------|---------------------------|
| 0  | Unknown | |
| 1  | Power on | Normal first boot or power cut |
| 2  | External pin | Reset button / EN pin |
| 3  | Software | `restart` button, OTA update, ESPHome safe-mode reboot |
| 4  | Panic | **Crash** (exception / abort) |
| 5  | Interrupt watchdog | **Hang** with interrupts blocked |
| 6  | Task watchdog | **Hang**: something blocked the main loop too long |
| 7  | Other watchdog | **Hang** |
| 8  | Deep sleep wake | Expected if you use deep sleep |
| 9  | Brownout | **Power problem**: weak supply, long/thin cable, current spikes |
| 10 | SDIO | |
| 11 | USB | Reset over USB |
| 12 | JTAG | Debugger |
| 13 | eFuse error | |
| 14 | Power glitch | **Power problem** |
| 15 | CPU lockup | **Crash** |

## What the app can work out

- **Weak signal:** `wifi_rssi` below about -75 dBm.
- **Dropouts:** `wifi_drops` or `api_drops` going up between two scans.
- **Crash / reboot loop:** `uptime_s` going *down* between two scans, plus
  `reset_reason` saying why.
- **Memory leak:** `min_free_heap_kb` dropping steadily over hours.
- **Device offline from Wi-Fi but alive:** still advertising, but flag bit0 clear.
- **Device dead:** no advertisements at all.
