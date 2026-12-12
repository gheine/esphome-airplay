import esphome.codegen as cg
from esphome.components import media_source, psram, socket
from esphome.components.const import CONF_SOURCES
import esphome.config_validation as cv
from esphome.const import (
    CONF_BUFFER_SIZE,
    CONF_DISABLED,
    CONF_ID,
    CONF_NAME,
    CONF_PLATFORM,
    CONF_PORT,
    CONF_SPEAKER,
    CONF_TASK_STACK_IN_PSRAM,
)
from esphome.core import CORE
import esphome.final_validate as fv
from esphome.types import ConfigType

from . import AirPlayMediaSource

AUTO_LOAD = ["audio", "airplay_alac", "airplay_raop", "ring_buffer", "socket"]
DEPENDENCIES = ["network"]

# rtp.c indexes its jitter buffer by sequence number modulo a power of two: 512 packets of 352 stereo 16-bit
# samples (1408 bytes, about 4 s) at least, 1024 at most; any bytes beyond that power of two stay unused
PACKET_SIZE = 1408
MIN_BUFFER_SIZE = 512 * PACKET_SIZE
MAX_BUFFER_SIZE = 1024 * PACKET_SIZE

# The mDNS instance is "<12 hex digits>@<name>" and a DNS label holds 63 bytes
MAX_NAME_BYTES = 50

SPEAKER_SOURCE_PIPELINES = ("media_pipeline", "announcement_pipeline")


def _pipeline_speakers(full_config: ConfigType, source_id) -> list:
    return [
        player[pipeline][CONF_SPEAKER]
        for player in full_config.get("media_player", [])
        if player.get(CONF_PLATFORM) == "speaker_source"
        for pipeline in SPEAKER_SOURCE_PIPELINES
        if pipeline in player and source_id in player[pipeline][CONF_SOURCES]
    ]


def _consume_sockets(config: ConfigType) -> ConfigType:
    # RTSP: the listener, the session and a second sender taking over; DACP: a command to the sender;
    # RTP: audio, control and timing
    socket.consume_sockets(1, "airplay", socket.SocketType.TCP_LISTEN)(config)
    socket.consume_sockets(3, "airplay")(config)
    socket.consume_sockets(3, "airplay", socket.SocketType.UDP)(config)
    return config


def _resolve_name(config: ConfigType) -> ConfigType:
    name = config.get(CONF_NAME) or CORE.friendly_name or CORE.name
    if len(name.encode()) > MAX_NAME_BYTES:
        raise cv.Invalid(
            f"The AirPlay name '{name}' is longer than {MAX_NAME_BYTES} bytes; set a shorter '{CONF_NAME}'",
            path=[CONF_NAME],
        )
    config[CONF_NAME] = name
    return config


CONFIG_SCHEMA = cv.All(
    media_source.media_source_schema(AirPlayMediaSource)
    .extend(
        {
            cv.Optional(CONF_NAME): cv.All(cv.string_strict, cv.Length(min=1)),
            cv.Optional(CONF_PORT, default=5000): cv.port,
            cv.Optional(CONF_BUFFER_SIZE, default=MIN_BUFFER_SIZE): cv.int_range(
                min=MIN_BUFFER_SIZE, max=MAX_BUFFER_SIZE
            ),
            cv.Optional(CONF_TASK_STACK_IN_PSRAM): psram.validate_task_stack_in_psram,
        }
    )
    .extend(cv.COMPONENT_SCHEMA),
    cv.only_on_esp32,
    cv.only_with_framework("esp-idf"),
    _resolve_name,
    _consume_sockets,
)


def _final_validate(config: ConfigType) -> ConfigType:
    full_config = fv.full_config.get()
    if "psram" not in full_config:
        raise cv.Invalid("The AirPlay jitter buffer needs PSRAM; add a 'psram:' block")
    if full_config.get("mdns", {}).get(CONF_DISABLED):
        raise cv.Invalid("AirPlay senders find the receiver through mDNS, which is disabled")
    receivers = [
        source
        for source in full_config.get("media_source", [])
        if source.get(CONF_PLATFORM) == "airplay"
    ]
    if len(receivers) > 1:
        raise cv.Invalid("Only one AirPlay media source is supported")
    # The source plays through one speaker, which it also stops when the sender skips, seeks or pauses
    pipelines = len(_pipeline_speakers(full_config, config[CONF_ID]))
    if pipelines != 1:
        raise cv.Invalid(
            f"The AirPlay media source '{config[CONF_ID]}' is in the sources of {pipelines} speaker_source "
            "pipelines; add it to exactly one"
        )
    return config


FINAL_VALIDATE_SCHEMA = _final_validate


async def to_code(config: ConfigType) -> None:
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    await media_source.register_media_source(var, config)

    cg.add(var.set_service_name(config[CONF_NAME]))
    cg.add(var.set_port(config[CONF_PORT]))
    cg.add(var.set_buffer_size(config[CONF_BUFFER_SIZE]))
    (speaker_id,) = _pipeline_speakers(CORE.config, config[CONF_ID])
    cg.add(var.set_speaker(await cg.get_variable(speaker_id)))
    if config.get(CONF_TASK_STACK_IN_PSRAM):
        cg.add(var.set_task_stack_in_psram(True))
        psram.request_external_task_stack()
