import esphome.codegen as cg
from esphome.components import text_sensor
import esphome.config_validation as cv
from esphome.const import CONF_TYPE
from esphome.types import ConfigType

from . import CONF_AIRPLAY_ID, AirPlayMediaSource, airplay_ns

CONF_SENDER = "sender"

TrackField = airplay_ns.enum("TrackField", is_class=True)
TRACK_FIELDS = {
    "title": TrackField.TITLE,
    "artist": TrackField.ARTIST,
    "album": TrackField.ALBUM,
}


def _schema(icon: str) -> cv.Schema:
    return text_sensor.text_sensor_schema(icon=icon).extend(
        {cv.GenerateID(CONF_AIRPLAY_ID): cv.use_id(AirPlayMediaSource)}
    )


CONFIG_SCHEMA = cv.typed_schema(
    {
        CONF_SENDER: _schema("mdi:cellphone-sound"),
        "title": _schema("mdi:music-note"),
        "artist": _schema("mdi:account-music"),
        "album": _schema("mdi:album"),
    },
    key=CONF_TYPE,
    default_type=CONF_SENDER,
)


async def to_code(config: ConfigType) -> None:
    parent = await cg.get_variable(config[CONF_AIRPLAY_ID])
    sensor = await text_sensor.new_text_sensor(config)
    if (field := TRACK_FIELDS.get(config[CONF_TYPE])) is not None:
        cg.add(parent.set_track_text_sensor(field, sensor))
    else:
        cg.add(parent.set_sender_text_sensor(sensor))
