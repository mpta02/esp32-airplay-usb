import esphome.codegen as cg
from esphome.components import audio, speaker
import esphome.config_validation as cv
from esphome.const import (
    CONF_BITS_PER_SAMPLE,
    CONF_BUFFER_SIZE,
    CONF_ID,
    CONF_NUM_CHANNELS,
    CONF_SAMPLE_RATE,
)
from esphome.cpp_generator import MockObj
from esphome.types import ConfigType

from .. import DOMAIN, HttpAudioStreamSpeaker

AudioStreamInfo = audio.audio_ns.class_("AudioStreamInfo")

CONF_PORT = "port"
CONF_MAX_CLIENTS = "max_clients"
CONF_MOUNT = "mount"
CONF_STREAM_PASSWORD = "stream_password"
CONF_STATUS_PROVIDER = "status_provider"

BITS_PER_SAMPLE_OPTIONS = [8, 16, 24, 32]
# 64 KiB Ringpuffer: ~360 ms Stereo-16bit-44.1k-Audio; der Producer blockt,
# wenn der Puffer voll ist (Rückstoss an die Pipeline).
DEFAULT_BUFFER_SIZE = 65536
DEFAULT_PORT = 8080
DEFAULT_MAX_CLIENTS = 4
DEFAULT_MOUNT = "/stream.wav"


def validate_mount(value: str) -> str:
    """Der Pfad muss mit / beginnen und darf keine Leerzeichen enthalten."""
    if not value.startswith("/"):
        raise cv.Invalid("mount must start with '/'", path=[CONF_MOUNT])
    if any(c.isspace() for c in value):
        raise cv.Invalid("mount must not contain whitespace", path=[CONF_MOUNT])
    return value


def validate_buffer_size(value: int) -> int:
    """Der Ringpuffer muss mindestens eine volle Chunk-Ausgabe (4 x 16 KiB) halten."""
    if value < 4 * 16384:
        raise cv.Invalid(
            f"buffer_size must be at least {4 * 16384} bytes for this component",
            path=[CONF_BUFFER_SIZE],
        )
    return value


def set_stream_limits(config: ConfigType) -> ConfigType:
    """Fixiert das Pipeline-Format auf genau das konfigurierte Format.

    Dadurch liefert die Media-Pipeline immer genau dieses Format (kein
    Resampling, bit-exakt für 44.1 kHz von AirPlay/RAOP).
    """
    bits_per_sample = int(config[CONF_BITS_PER_SAMPLE])
    channels = config[CONF_NUM_CHANNELS]
    sample_rate = config[CONF_SAMPLE_RATE]
    audio.set_stream_limits(
        min_bits_per_sample=bits_per_sample,
        max_bits_per_sample=bits_per_sample,
        min_channels=channels,
        max_channels=channels,
        min_sample_rate=sample_rate,
        max_sample_rate=sample_rate,
    )(config)
    return config


CONFIG_SCHEMA = cv.All(
    speaker.SPEAKER_SCHEMA.extend(
        {
            cv.GenerateID(): cv.declare_id(HttpAudioStreamSpeaker),
            cv.Optional(CONF_SAMPLE_RATE, default=44100): cv.int_range(
                min=8000, max=96000
            ),
            cv.Optional(CONF_BITS_PER_SAMPLE, default="16bit"): cv.All(
                cv.float_with_unit("bits", "bit"),
                cv.one_of(*BITS_PER_SAMPLE_OPTIONS),
            ),
            cv.Optional(CONF_NUM_CHANNELS, default=2): cv.int_range(min=1, max=2),
            cv.Optional(CONF_BUFFER_SIZE, default=DEFAULT_BUFFER_SIZE): cv.All(
                cv.positive_not_null_int,
                validate_buffer_size,
            ),
            cv.Optional(CONF_PORT, default=DEFAULT_PORT): cv.int_range(
                min=1024, max=65535
            ),
            cv.Optional(CONF_MAX_CLIENTS, default=DEFAULT_MAX_CLIENTS): cv.int_range(
                min=1, max=16
            ),
            cv.Optional(CONF_MOUNT, default=DEFAULT_MOUNT): validate_mount,
            # Optional: einfacher Basic-Auth-Schutz (z.B. !secret stream_password).
            # Leer = offen im LAN.
            cv.Optional(CONF_STREAM_PASSWORD, default=""): cv.string,
            # Optional: Status/Debug-Provider (Lambda -> JSON-String). Wird von
            # der Unterseite /debug (und /debug.json) live angezeigt. Die Lambda
            # läuft auf dem HTTP-Client-Task: nur threadsichere Accessor nutzen
            # (Atomics, id(...)->is_running() usw., ESP-IDF-APIs).
            cv.Optional(CONF_STATUS_PROVIDER): cv.returning_lambda,
        }
    ),
    set_stream_limits,
)


def stream_info(config: ConfigType) -> MockObj:
    """Das C++-AudioStreamInfo für das konfigurierte Format."""
    return AudioStreamInfo(
        int(config[CONF_BITS_PER_SAMPLE]),
        config[CONF_NUM_CHANNELS],
        config[CONF_SAMPLE_RATE],
    )


async def to_code(config: ConfigType) -> None:
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    await speaker.register_speaker(var, config)
    cg.add(var.set_stream_info(stream_info(config)))
    cg.add(var.set_port(config[CONF_PORT]))
    cg.add(var.set_max_clients(config[CONF_MAX_CLIENTS]))
    cg.add(var.set_mount(config[CONF_MOUNT]))
    cg.add(var.set_ring_size(config[CONF_BUFFER_SIZE]))
    cg.add(var.set_stream_password(config.get(CONF_STREAM_PASSWORD, "")))

    if CONF_STATUS_PROVIDER in config:
        cg.add(
            var.set_status_provider(
                await cg.process_lambda(
                    config[CONF_STATUS_PROVIDER],
                    [],
                    return_type=cg.std_string,
                )
            )
        )