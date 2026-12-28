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

# HINWEIS (Compile-Fehler-Falle): Ein Modul-Attribut `includes` in einer
# Component-Python-Datei wird von ESPHome NICHT automatisch eingesammelt —
# die ESP-IDF-Header (esp_system.h, esp_wifi.h) für das `status_provider`-
# Lambda deshalb direkt in speaker/http_audio_stream.h einbinden. Das generierte
# esphome.h bindet diesen Header ein, und main.cpp bindet esphome.h ein — damit
# stehen die Header den YAML-Lambdas zur Verfügung. Ein `#include` direkt in
# einer YAML-Lambda bleibt im Funktionskörper und ist dort für extern "C"
# -Header illegal.

http_audio_stream_ns = cg.esphome_ns.namespace("http_audio_stream")
HttpAudioStreamSpeaker = http_audio_stream_ns.class_(
    "HttpAudioStreamSpeaker", speaker.Speaker, cg.Component
)