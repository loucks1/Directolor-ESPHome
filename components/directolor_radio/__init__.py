import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components import nrf24, switch
from esphome.const import CONF_ID, CONF_NAME

# Namespace and classes
directolor_radio_ns = cg.esphome_ns.namespace("directolor_radio")
DirectolorRadio = directolor_radio_ns.class_("DirectolorRadio", cg.Component)
DirectolorTxPipeliningSwitch = directolor_radio_ns.class_(
    "DirectolorTxPipeliningSwitch", switch.Switch, cg.Component
)

DEPENDENCIES = ["nrf24"]
AUTO_LOAD = ["switch"]

CONF_NRF24_ID = "nrf24_id"
CONF_TX_PIPELINING = "tx_pipelining"

# Boots OFF. setup() publishes that state and does not call write_state(), so a
# reboot never enables pipelining or writes the radio.
TX_PIPELINING_SCHEMA = switch.switch_schema(
    DirectolorTxPipeliningSwitch,
    icon="mdi:pipe",
    default_restore_mode="ALWAYS_OFF",
).extend(cv.COMPONENT_SCHEMA)

CONFIG_SCHEMA = cv.Schema(
    {
        cv.GenerateID(): cv.declare_id(DirectolorRadio),
        cv.Required(CONF_NRF24_ID): cv.use_id(nrf24.NRF24Component),
        cv.Optional("directolor_code_attempts", default=3): cv.int_range(min=1, max=10),
        cv.Optional("message_send_repeats", default=513): cv.int_range(min=1, max=1000),
        cv.Optional("intermessage_cooldown", default=100): cv.int_range(min=0, max=2000),
        cv.Optional(
            CONF_TX_PIPELINING,
            default={CONF_NAME: "NRF24 TX Pipelining"},
        ): TX_PIPELINING_SCHEMA,
    }
).extend(cv.COMPONENT_SCHEMA)


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)

    nrf24_var = await cg.get_variable(config[CONF_NRF24_ID])
    cg.add(var.set_nrf24(nrf24_var))
    cg.add(var.set_directolor_code_attempts(config["directolor_code_attempts"]))
    cg.add(var.set_message_send_repeats(config["message_send_repeats"]))
    cg.add(var.set_cooldown(config["intermessage_cooldown"]))

    pipelining_conf = config[CONF_TX_PIPELINING]
    pipelining = await switch.new_switch(pipelining_conf)
    await cg.register_component(pipelining, pipelining_conf)
    cg.add(pipelining.set_parent(var))
