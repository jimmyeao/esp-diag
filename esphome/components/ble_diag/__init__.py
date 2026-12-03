"""ble_diag: broadcast device health in BLE advertisements for a phone app to read.

See PROTOCOL.md at the repository root for the byte layout.
"""

import esphome.codegen as cg
from esphome.components import esp32_ble
from esphome.components.esp32 import request_bluetooth
from esphome.components.esp32_ble import CONF_BLE_ID
import esphome.config_validation as cv
from esphome.const import CONF_ID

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
