import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components import cover
from esphome.const import CONF_RESTORE_MODE

directolor_radio_ns = cg.esphome_ns.namespace("directolor_radio")
DirectolorRadio = directolor_radio_ns.class_("DirectolorRadio", cg.Component)

directolor_cover_ns = cg.esphome_ns.namespace("directolor_cover")
DirectolorCover = directolor_cover_ns.class_("DirectolorCover", cover.Cover, cg.Component)
DirectolorCoverRestoreMode = directolor_cover_ns.enum("DirectolorCoverRestoreMode")
RESTORE_MODES = {
    "NO_RESTORE": DirectolorCoverRestoreMode.DIRECTOLOR_COVER_NO_RESTORE,
    "RESTORE": DirectolorCoverRestoreMode.DIRECTOLOR_COVER_RESTORE,
}

CONFIG_SCHEMA = cover.cover_schema(DirectolorCover).extend(
    {
        cv.GenerateID(): cv.declare_id(DirectolorCover),
        cv.Required("directolor_radio_id"): cv.use_id(DirectolorRadio),
        cv.Required("radio_code"): cv.All(
            cv.ensure_list(cv.hex_int_range(min=0, max=255)),
            cv.Length(min=4, max=4),
        ),
        cv.Optional("movement_duration", default="0s"): cv.positive_time_period_seconds,
        cv.Optional("tilt_duration", default="5000ms"): cv.positive_time_period_milliseconds,
        cv.Required("channel"): cv.int_range(min=1, max=15),
        cv.Optional("tilt_supported", default=False): cv.boolean,
        cv.Optional(CONF_RESTORE_MODE, default="RESTORE"): cv.enum(RESTORE_MODES, upper=True),
    }
).extend(cv.COMPONENT_SCHEMA)


async def to_code(config):
    var = await cover.new_cover(config)
    await cg.register_component(var, config)

    parent = await cg.get_variable(config["directolor_radio_id"])
    cg.add(var.set_radio_hub(parent))

    cg.add(var.set_radio_code(config["radio_code"]))
    cg.add(var.set_movement_duration(config["movement_duration"].total_seconds))
    cg.add(var.set_tilt_duration(config["tilt_duration"]))
    cg.add(var.set_tilt_supported(config["tilt_supported"]))
    cg.add(var.set_channel(config["channel"]))
    cg.add(var.set_restore_mode(config[CONF_RESTORE_MODE]))
