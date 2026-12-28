import esphome.codegen as cg
from esphome.components import audio, esp32, speaker, usb_host
import esphome.config_validation as cv
from esphome.const import CONF_ID

DEPENDENCIES = ["esp32", "usb_host"]
AUTO_LOAD = ["audio", "ring_buffer"]

AutoUSBSpeaker = cg.esphome_ns.namespace("usb_audio_auto").class_(
    "AutoUSBSpeaker", speaker.Speaker, cg.Component
)


def configure_usb(config):
    # ESP32-S3: 150 periodic FIFO words, with room for control and feedback.
    audio.set_stream_limits(
        min_bits_per_sample=16,
        max_bits_per_sample=16,
        min_channels=2,
        max_channels=2,
        min_sample_rate=44100,
        max_sample_rate=44100,
    )(config)
    usb_host.request_periodic_fifo(out_bytes=600)
    return config


CONFIG_SCHEMA = cv.All(
    speaker.SPEAKER_SCHEMA.extend(
        {cv.GenerateID(): cv.declare_id(AutoUSBSpeaker)}
    ).extend(cv.COMPONENT_SCHEMA),
    esp32.only_on_variant(supported=[esp32.VARIANT_ESP32S3]),
    configure_usb,
)


async def to_code(config):
    esp32.add_idf_component(name="espressif/usb_host_uac", ref="1.5.1")
    esp32.add_idf_component(name="averyy/usb_host_uac2", ref="0.2.0")
    esp32.set_idf_sdkconfig_default("CONFIG_UAC_NUM_ISOC_URBS", 6)
    esp32.set_idf_sdkconfig_default("CONFIG_UAC_FREQ_NUM_MAX", 16)
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    await speaker.register_speaker(var, config)
