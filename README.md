# ESP Diag: ESPHome health over Bluetooth

An ESPHome external component that makes an ESP32 broadcast its own health
in its Bluetooth advertisements:

- Wi-Fi signal strength and channel
- Wi-Fi dropouts and Home Assistant disconnects since boot
- Why it last restarted (crash, hang, brownout, power-on…), and after a crash, what kind, where in the code and in which task
- Uptime
- Free memory, and the lowest it has been since boot
- Which Wi-Fi access point it's on, and how often it has switched (useful on mesh networks)
- How many times it has started in total, kept across power cuts
- How long the main loop has been taking: a slow one means a component is blocking
- Its ESPHome version

A phone or computer reads it just by **scanning**: no pairing and no connection.
It keeps working when the device's Wi-Fi is down, which is when you need it most.

## Install

Add this to any ESP32 device's YAML, then install the update as usual (over Wi-Fi is fine):

```yaml
external_components:
  - source: github://jimmyeao/esp-diag
    components: [ble_diag]

ble_diag:
```

Options:

```yaml
ble_diag:
  update_interval: 1s         # how often the broadcast values refresh (default 1s)
  broadcast_interval: 500ms   # how often the broadcast goes out (default 500ms, 100ms to 10s)
  company_id: 0xFFFF          # Bluetooth company ID in the packet (default 0xFFFF, the "testing" ID)
  history: true               # keep a week of hourly health on the device (default true)
```

### History

With `history: true`, the device keeps its own record of each hour for the last week:
- Wi-Fi signal (average and weakest)
- time on Wi-Fi and on Home Assistant
- dropouts
- restarts, with the reason
- main-loop stalls

It broadcasts this alongside its live readings. When the ESP Diag app hasn't been nearby for a while (for example overnight, or with the app closed), it fills in the gap the next time it hears the device:
- the last day within about half a minute
- the whole week within about three minutes

The record is kept in RTC memory, about 1 KB. It survives crashes, watchdog restarts and OTA updates, but not power cuts.

History packets take every other broadcast, so live readings go out about once a second instead of twice. Set `history: false` to turn it off.

### Radio use

On its own, `ble_diag` sends one short broadcast every 500 ms that phones can read but not connect to.
That takes well under 1% of the radio's time, which the ESP32 shares with Wi-Fi, so it's fine to put on
dozens of devices in one house.

### Requirements

- **An ESP32 with Bluetooth:** ESP32, C3, S3, C6 or H2. The ESP32-S2 and ESP8266 have no Bluetooth.
- **ESPHome 2026.11 or newer.** It's tested with 2026.11.2 and the ESP-IDF framework (ESPHome's default for ESP32).
- **Room for Bluetooth.** It adds a few hundred KB of firmware and some RAM. Very large configs (cameras,
  big displays) on boards without PSRAM may not fit.

It can sit alongside other ESPHome Bluetooth components. A `bluetooth_proxy` makes no difference.
With a component that broadcasts too (`esp32_ble_server`, `improv_ble`, `esp32_ble_beacon`), `ble_diag`
shares ESPHome's broadcasting instead: that uses ESPHome's own timing (every 20 to 40 ms) and ignores
`broadcast_interval`.

## Checking it works

Use a generic BLE scanner app such as nRF Connect. Find the device by its ESPHome name and look for
manufacturer data starting `0xFFFF` followed by `E1`. The values change every second.

The byte layout, and what each field can tell you, is in [PROTOCOL.md](PROTOCOL.md).

## Files

- [`esphome/components/ble_diag/`](esphome/components/ble_diag/): the component.
- [`esphome/example.yaml`](esphome/example.yaml): a minimal device using it.
- [`esphome/test-dropout.yaml`](esphome/test-dropout.yaml): a test build with a button that takes the
  device off Wi-Fi for 20 s, for testing the dropout counter without turning your router off.
  It also has buttons that crash the device (a null pointer) and hang it (caught by the task watchdog), for
  testing crash packets. For testing only; don't add it to real devices.

## Licence

MIT. See [LICENSE](LICENSE).
