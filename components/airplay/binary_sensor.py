import esphome.codegen as cg
from esphome.components import binary_sensor
import esphome.config_validation as cv
from esphome.types import ConfigType

from . import CONF_AIRPLAY_ID, AirPlayMediaSource

CONFIG_SCHEMA = binary_sensor.binary_sensor_schema(icon="mdi:cast-audio").extend(
    {cv.GenerateID(CONF_AIRPLAY_ID): cv.use_id(AirPlayMediaSource)}
)


async def to_code(config: ConfigType) -> None:
    parent = await cg.get_variable(config[CONF_AIRPLAY_ID])
    sensor = await binary_sensor.new_binary_sensor(config)
    cg.add(parent.set_active_binary_sensor(sensor))
