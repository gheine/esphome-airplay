import esphome.codegen as cg
from esphome.components import sensor
import esphome.config_validation as cv
from esphome.const import CONF_TYPE, ENTITY_CATEGORY_DIAGNOSTIC, STATE_CLASS_TOTAL_INCREASING
from esphome.types import ConfigType

from . import CONF_AIRPLAY_ID, AirPlayMediaSource, airplay_ns

StreamCounter = airplay_ns.enum("StreamCounter", is_class=True)
STREAM_COUNTERS = {
    "lost_packets": (StreamCounter.LOST_PACKETS, "mdi:package-variant-remove"),
    "late_packets": (StreamCounter.LATE_PACKETS, "mdi:timer-alert-outline"),
    "recovered_packets": (StreamCounter.RECOVERED_PACKETS, "mdi:package-variant-closed-check"),
    "decode_errors": (StreamCounter.DECODE_ERRORS, "mdi:alert-circle-outline"),
    "dropped_packets": (StreamCounter.DROPPED_PACKETS, "mdi:tray-full"),
    "drift_corrections": (StreamCounter.DRIFT_CORRECTIONS, "mdi:sine-wave"),
}


def _schema(icon: str) -> cv.Schema:
    return sensor.sensor_schema(
        icon=icon,
        accuracy_decimals=0,
        state_class=STATE_CLASS_TOTAL_INCREASING,
        entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
    ).extend({cv.GenerateID(CONF_AIRPLAY_ID): cv.use_id(AirPlayMediaSource)})


CONFIG_SCHEMA = cv.typed_schema(
    {name: _schema(icon) for name, (_, icon) in STREAM_COUNTERS.items()},
    key=CONF_TYPE,
)


async def to_code(config: ConfigType) -> None:
    parent = await cg.get_variable(config[CONF_AIRPLAY_ID])
    counter, _ = STREAM_COUNTERS[config[CONF_TYPE]]
    sensor_ = await sensor.new_sensor(config)
    cg.add(parent.set_counter_sensor(counter, sensor_))
