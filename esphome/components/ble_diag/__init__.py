"""ble_diag: broadcast device health in BLE advertisements for a phone app to read.

See PROTOCOL.md at the repository root for the byte layout.
"""

import logging

import esphome.codegen as cg
from esphome.components import esp32_ble
from esphome.components.esp32 import add_idf_sdkconfig_option, get_esp32_variant, request_bluetooth
from esphome.components.esp32.const import VARIANT_ESP32
from esphome.components.esp32_ble import CONF_BLE_ID
import esphome.config_validation as cv
from esphome.const import CONF_ID
from esphome.core import CORE

_LOGGER = logging.getLogger(__name__)

AUTO_LOAD = ["esp32_ble"]
DEPENDENCIES = ["esp32"]
CODEOWNERS = []

CONF_COMPANY_ID = "company_id"

ble_diag_ns = cg.esphome_ns.namespace("ble_diag")
BLEDiag = ble_diag_ns.class_("BLEDiag", cg.PollingComponent)

CONFIG_SCHEMA = cv.Schema(
    {
        cv.GenerateID(): cv.declare_id(BLEDiag),
        cv.GenerateID(CONF_BLE_ID): cv.use_id(esp32_ble.ESP32BLE),
        # 0xFFFF is the Bluetooth SIG ID reserved for testing / unregistered use.
        cv.Optional(CONF_COMPANY_ID, default=0xFFFF): cv.hex_uint16_t,
    }
).extend(cv.polling_component_schema("5s"))

FINAL_VALIDATE_SCHEMA = esp32_ble.validate_variant


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    cg.add(var.set_company_id(config[CONF_COMPANY_ID]))

    cg.add_define("USE_ESP32_BLE_ADVERTISING")
    cg.add_define("USE_ESP32_BLE_UUID")
    request_bluetooth()
    _prefer_psram_for_bluetooth()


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
