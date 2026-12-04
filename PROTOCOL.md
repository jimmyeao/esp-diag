# ESPHome BLE Diag broadcast format

The device puts its health numbers in the **manufacturer-specific data** of its
normal BLE advertisement. A phone only has to scan: no pairing, no connection.

## Packet budget

A legacy BLE advertisement holds 31 bytes. ESPHome already uses 3 for flags,
and may use 4 more for "appearance" if `esp32_ble_server` is in the config.
The manufacturer data block costs 2 bytes of header plus its payload, so the
payload is kept to **22 bytes**. That leaves 31 - 3 - 4 - 2 - 22 = 0 spare bytes
in the worst case. The device name goes in the scan response, which iOS reads
automatically. Scan responses are often missed at long range, so the name is
also sent in name packets (below).

## Layout (all multi-byte values little-endian)

| Offset | Size | Field            | Notes |
|-------:|-----:|------------------|-------|
| 0      | 2    | company_id       | `0xFFFF` by default (Bluetooth SIG "testing" ID). Configurable. |
| 2      | 1    | magic_version    | High nibble `0xE` = magic, low nibble = version. v1 → `0xE1`. |
| 3      | 3    | device_id        | Last 3 bytes of the Wi-Fi MAC. iOS hides BLE MACs, so this is how the app tells devices apart and matches them to Home Assistant. |
| 6      | 1    | flags            | bit0 Wi-Fi connected · bit1 Home Assistant API client connected · bit2 fallback hotspot (`ap:`) is on · bits 3-7 reserved (0) |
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
| 18     | 2    | wifi_up_permille | uint16, info version 2+. Share of the time since boot on Wi-Fi, in tenths of a percent (0-1000). `0xFFFF` = unknown. Version 1 sends `0`. |
| 20     | 2    | api_up_permille  | uint16, info version 2+. Same for the Home Assistant API. `0xFFFF` = no API in this config. |

Decoders must accept longer info packets too, and reject shorter ones.

## History packet

With `history: true` (the default), the device keeps a bucket for each hour, for the last 168 hours (a week). Buckets are kept in RTC memory: they survive crashes, watchdog restarts and OTA updates, but not power cuts. History packets have their own magic nibble, `0xC`.

When there's time for two broadcasts per update (the default 500 ms broadcast with a 1 s update), a history packet goes out halfway between status or info packets. Otherwise every other update sends one instead.

Each packet carries two buckets, counted back from the hour being filled now. Packets alternate between two cursors:
- one cycles through the last 24 hours
- the other cycles through all 168

| Offset | Size | Field          | Notes |
|-------:|-----:|----------------|-------|
| 0      | 2    | company_id     | As in the status packet. |
| 2      | 1    | magic_version  | High nibble `0xC`, low nibble = history version. v1 → `0xC1`. |
| 3      | 3    | device_id      | As in the status packet. |
| 6      | 2    | current        | uint16. Number of the bucket being filled. Counts up by one an hour, carries on across soft restarts, and wraps from 65519 to 0 (65520 is a multiple of 168). Restarts from 0 after a power cut. |
| 8      | 1    | age            | How far into the current bucket it is, in units of 16 s (225 = an hour). |
| 9      | 1    | first_offset   | Which bucket comes first in this packet: 0 is the current (unfinished) one, 1 the hour before, and so on. The second bucket is `first_offset + 1`. |
| 10     | 6    | bucket A       | The bucket at `first_offset`. |
| 16     | 6    | bucket B       | The bucket at `first_offset + 1`. |

Each bucket:

| Byte | Field    | Notes |
|-----:|----------|-------|
| 0    | avg_rssi | Average Wi-Fi signal while connected, as positive dB (48 = -48 dBm). `0` = never connected that hour. |
| 1    | min_rssi | Weakest Wi-Fi signal that hour, as positive dB. `0` = never connected. |
| 2    | wifi_up  | Share of the hour on Wi-Fi, 0-200 (half a percent each). Up to two minutes of connecting after a restart count as on Wi-Fi. `255` with the rest of the bucket not all `0xFF`: no Wi-Fi in this config (such as Ethernet). `255` with the whole bucket `0xFF` marks an empty slot: nothing stored that far back. |
| 3    | api_up   | Same for the Home Assistant API. `255` = no API in this config. |
| 4    | drops    | High nibble: Wi-Fi dropouts. Low nibble: API disconnects. Each stops at 15. |
| 5    | events   | Bit 7: it started during this hour. Bits 4-6: worst main-loop stall (0 none, 1 ≥ 250 ms, 2 ≥ 500 ms, 3 ≥ 1 s, 4 ≥ 2 s, 5 ≥ 5 s). Bits 0-3: reset reason of the latest start this hour (see below). |

The device has no clock. The phone places a bucket by when the packet arrived: the current bucket started `age` ago, and bucket `n` started `n` hours before that. Hours are counted in the device's running time, so time spent restarting (a few seconds each) is left out.

The bucket the device's history began in is marked as a start, usually with reset reason "power on". That marks when the history began, not a fault.

## Name packet

Every 30 updates the device sends its name in **name packets**, in place of status packets, so a
phone that never gets the scan response still learns it. With the default 1 s update, that's every
30 s. The friendly name is used, or the node name if there's none, cut to 30 bytes at a UTF-8
character boundary. Name packets have their own magic nibble, `0xB`.

| Offset | Size | Field         | Notes |
|-------:|-----:|---------------|-------|
| 0      | 2    | company_id    | As in the status packet. |
| 2      | 1    | magic_version | High nibble `0xB`, low nibble = version. v1 → `0xB1`. |
| 3      | 3    | device_id     | As in the status packet. |
| 6      | 1    | part          | High nibble: this part, from 0. Low nibble: how many parts (1 or 2). |
| 7      | 15   | text          | UTF-8 bytes of this part of the name, padded with `0`. |

Names over 15 bytes go out in two parts, on consecutive updates. Join the parts in order and drop
the trailing zeros. A part can end part way through a character, so decode the joined bytes, not
each part.

## Crash packet

When the device restarted because of a crash or a watchdog, and it managed to save the details, it
sends a **crash packet** every 30 updates, half way between name packets, for as long as it keeps
running. The details are saved in RTC memory by ESP-IDF's panic handler, so they survive the restart
but not a power cut, and they're used up by the start that follows the crash. Crash packets have their
own magic nibble, `0xA`.

| Offset | Size | Field         | Notes |
|-------:|-----:|---------------|-------|
| 0      | 2    | company_id    | As in the status packet. |
| 2      | 1    | magic_version | High nibble `0xA`, low nibble = version. v1 → `0xA1`. |
| 3      | 3    | device_id     | As in the status packet. |
| 6      | 1    | kind_core     | High nibble: what happened (below). Low nibble: the CPU core it happened on. |
| 7      | 1    | cause         | For kind 1: the CPU's exception cause, `EXCCAUSE` on Xtensa chips (ESP32, S2, S3) or `mcause` on RISC-V chips (C3, C6, H2). `255` otherwise. |
| 8      | 4    | pc            | uint32. Code address where it happened. For `abort()`, the address that called it. Decode it against the firmware's `.elf`, for example with `addr2line`. |
| 12     | 1    | flags         | bit0: it read or wrote memory near address 0, almost always a null pointer · bit1: RISC-V chip, so `cause` is `mcause` · bits 2-7 reserved (0) |
| 13     | 9    | task          | Name of the FreeRTOS task that was running, such as `loopTask` (ESPHome's main loop). Padded with `0`; not terminated when it's 9 bytes long. |

Kinds:

| Value | Meaning |
|------:|---------|
| 1 | CPU exception, such as a bad memory access (Xtensa `LoadProhibited` is cause 28, `StoreProhibited` 29) |
| 2 | `abort()` was called, for example by a failed `assert` or running out of memory in C++ |
| 3 | Interrupt watchdog: interrupts were blocked too long |
| 4 | Task watchdog: a task (usually `loopTask`) didn't let others run for too long |
| 5 | Other chip-level fault, such as a cache error |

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
  `reset_reason` saying why, and crash packets saying where.
- **Memory leak:** `min_free_heap_kb` dropping steadily over hours.
- **Device offline from Wi-Fi but alive:** still advertising, but flag bit0 clear.
- **Device dead:** no advertisements at all.
- **Time off Wi-Fi, dropouts and restarts while no phone was listening:** from history packets.
