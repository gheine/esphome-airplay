import esphome.codegen as cg
from esphome.components import media_source

CODEOWNERS = ["@gheine"]

CONF_AIRPLAY_ID = "airplay_id"

airplay_ns = cg.esphome_ns.namespace("airplay")
AirPlayMediaSource = airplay_ns.class_(
    "AirPlayMediaSource",
    cg.Component,
    media_source.MediaSource,
)
