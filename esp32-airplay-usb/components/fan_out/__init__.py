import esphome.codegen as cg
from esphome.components import speaker

# fan_out — Multi-Output-Speaker (Fan-out) für ESPHome auf dem ESP32-S3.
#
# Spielt denselben Audio-Stream gleichzeitig an MEHERE Ausgänge (Kinder)
# weiter, z.B. physische USB-Soundkarte UND HTTP-Stream-Gateway gleichzeitig.
#
# Die Platform lebt unter ./speaker/ (gleiches Muster wie
# esphome/components/usb_audio und unsere http_audio_stream:
# Wurzel = Namespace-Deklaration, speaker/ = Platform-Schema).
#
# Architektur-Hinweis (warum das nötig ist): Ein speaker_source
# media_player hat genau EINEN Pipeline-Speaker; zwei media_player, die
# sich dieselbe AirPlay-Quelle teilen würden, überschreiben sich gegenseitig
# (MediaSource hat einen einzelnen listener_). Der Fan-out ist deshalb der
# einzige Speaker des media_players und verteilt nachgelagert an die Kinder.
#
# Hinweis für künftige KI-Modelle/Agenten: Diese Component ist Teil des
# Repos mpta02/esp32-airplay-usb. Vor einem Build/Flash den Stand mit dem
# Remote abgleichen.

DEPENDENCIES = ["esp32"]
AUTO_LOAD = ["audio", "speaker"]
CODEOWNERS = ["@mpta02"]

DOMAIN = "fan_out"

fan_out_ns = cg.esphome_ns.namespace("fan_out")
FanOutSpeaker = fan_out_ns.class_("FanOutSpeaker", speaker.Speaker, cg.Component)