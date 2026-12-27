import esphome.codegen as cg
from esphome.components import speaker

# http_audio_stream — Gateway-Ausgabe für ESPHome auf dem ESP32-S3.
#
# Die Platform lebt unter ./speaker/ (analog zu esphome/components/usb_audio:
# Wurzel = Namespace-Deklaration, speaker/ = Platform-Schema).
#
# Hinweis für künftige KI-Modelle/Agenten: Diese Component ist ein eigenes,
# gepinntes Projekt des Nutzers (Repo mpta02/esp32-airplay-usb). Vor einem
# Build sollte der Stand mit dem Remote abgeglichen werden.

DEPENDENCIES = ["esp32"]
AUTO_LOAD = ["audio", "speaker"]
CODEOWNERS = ["@mpta02"]

DOMAIN = "http_audio_stream"

http_audio_stream_ns = cg.esphome_ns.namespace("http_audio_stream")
HttpAudioStreamSpeaker = http_audio_stream_ns.class_(
    "HttpAudioStreamSpeaker", speaker.Speaker, cg.Component
)