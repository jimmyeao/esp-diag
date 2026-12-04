"""ble_diag: broadcast device health in BLE advertisements for a phone app to read.

See PROTOCOL.md at the repository root for the byte layout.
"""

import logging
import re

import esphome.codegen as cg
from esphome.components import esp32_ble
from esphome.components.esp32 import add_idf_sdkconfig_option, get_esp32_variant, request_bluetooth
from esphome.components.esp32.const import VARIANT_ESP32
from esphome.components.esp32_ble import CONF_BLE_ID
import esphome.config_validation as cv
from esphome.const import CONF_ID, __version__ as ESPHOME_VERSION
from esphome.core import CORE

_LOGGER = logging.getLogger(__name__)

AUTO_LOAD = ["esp32_ble"]
DEPENDENCIES = ["esp32"]
CODEOWNERS = []

CONF_COMPANY_ID = "company_id"
CONF_BROADCAST_INTERVAL = "broadcast_interval"
CONF_HISTORY = "history"

# Components that advertise through esp32_ble's shared advertiser. With any of these, ble_diag
# shares it too; otherwise it advertises by itself, more slowly (see broadcast_() in ble_diag.cpp).
_SHARED_ADVERTISERS = ("esp32_ble_server", "esp32_ble_beacon", "improv_ble")

ble_diag_ns = cg.esphome_ns.namespace("ble_diag")
BLEDiag = ble_diag_ns.class_("BLEDiag", cg.PollingComponent)

CONFIG_SCHEMA = cv.Schema(
    {
        cv.GenerateID(): cv.declare_id(BLEDiag),
        cv.GenerateID(CONF_BLE_ID): cv.use_id(esp32_ble.ESP32BLE),
        # 0xFFFF is the Bluetooth SIG ID reserved for testing / unregistered use.
        cv.Optional(CONF_COMPANY_ID, default=0xFFFF): cv.hex_uint16_t,
        # How often the broadcast goes out. Readings change every update_interval; sending each
        # one about twice lets a phone catch it without filling the airwaves.
        cv.Optional(CONF_BROADCAST_INTERVAL, default="500ms"): cv.All(
            cv.positive_time_period_milliseconds,
            cv.Range(min=cv.TimePeriod(milliseconds=100), max=cv.TimePeriod(seconds=10)),
        ),
        # Keep a week of hourly health on the device and broadcast it, so the app can fill in the time
        # it wasn't listening. Costs about 1 KB of RTC memory and half the status broadcasts.
        cv.Optional(CONF_HISTORY, default=True): cv.boolean,
    }
).extend(cv.polling_component_schema("1s"))

FINAL_VALIDATE_SCHEMA = esp32_ble.validate_variant


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    cg.add(var.set_company_id(config[CONF_COMPANY_ID]))
    cg.add(var.set_broadcast_interval(config[CONF_BROADCAST_INTERVAL]))
    cg.add(var.set_history(config[CONF_HISTORY]))
    # Broadcast in the info packet, so the app can spot devices left on old firmware
    if m := re.match(r"(\d{4})\.(\d+)\.(\d+)", ESPHOME_VERSION):
        year, month, patch = (int(x) for x in m.groups())
        cg.add(var.set_esphome_version(max(0, min(255, year - 2000)), min(month, 255), min(patch, 255)))

    if _shares_advertising():
        cg.add_define("USE_ESP32_BLE_ADVERTISING")
        cg.add_define("USE_ESP32_BLE_UUID")
    else:
        cg.add_define("USE_BLE_DIAG_OWN_ADVERTISING")
        parent = await cg.get_variable(config[CONF_BLE_ID])
        esp32_ble.register_gap_event_handler(parent, var)
    request_bluetooth()
    _prefer_psram_for_bluetooth()
    # Keep crash details for the crash packet: see the end of ble_diag.cpp
    for symbol in ("panic_arch_fill_info", "panic_soc_fill_info"):
        cg.add_build_flag(f"-Wl,--wrap={symbol}")


def _shares_advertising() -> bool:
    """Whether something else on the device also advertises, so ble_diag must share."""
    if any(name in CORE.loaded_integrations for name in _SHARED_ADVERTISERS):
        return True
    return bool(CORE.config.get("esp32_ble", {}).get("advertising", False))


def _prefer_psram_for_bluetooth() -> None:
    """Keep the Bluetooth stack out of scarce internal RAM when the board has PSRAM.

    Turning on Bluetooth is what costs memory, not this component. On boards with PSRAM,
    ESPHome can move much of the stack there (esp32_ble: use_psram), but only if asked.
    Busy devices such as voice assistants and cameras can't spare the internal RAM, so do
    the same here unless the config has explicitly set use_psram itself.
    """
    if "psram" not in CORE.loaded_integrations:
        return
    if "use_psram" in CORE.config.get("esp32_ble", {}):
        return  # the user chose; respect it
    _LOGGER.info("ble_diag: board has PSRAM, so Bluetooth will allocate from PSRAM to save internal RAM")
    cg.add_define("USE_ESP32_BLE_PSRAM")
    # Same options esp32_ble applies for use_psram: true
    if get_esp32_variant() == VARIANT_ESP32:
        add_idf_sdkconfig_option("CONFIG_BT_ALLOCATION_FROM_SPIRAM_FIRST", True)
    add_idf_sdkconfig_option("CONFIG_BT_BLE_DYNAMIC_ENV_MEMORY", True)
