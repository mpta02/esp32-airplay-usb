import esphome.codegen as cg
from esphome.components import speaker
import esphome.config_validation as cv
from esphome.const import CONF_ID
from esphome.types import ConfigType

from .. import DOMAIN, FanOutSpeaker

# Hinweis: Der Fan-out selbst braucht keinen Status-Provider — die Debug-
# Unterseite (/debug) hängt am http_audio_stream-Speaker (dort lebt das
# Web-UI). dessen `status_provider`-Lambda kann per id(...) alle Entitäten
# lesen, auch die des Fan-outs.

CONF_OUTPUT_SPEAKERS = "output_speakers"


def validate_output_speakers(value):
    """Mindestens ein Ausgang, keine Selbstreferenz."""
    cv.Length(min=1)(value)
    return value


CONFIG_SCHEMA = cv.Schema(
    {
        cv.GenerateID(): cv.declare_id(FanOutSpeaker),
        # Liste von IDs anderer speaker-Komponenten (z.B. usb_audio,
        # http_audio_stream). Reihenfolge = Forward-Reihenfolge.
        cv.Required(CONF_OUTPUT_SPEAKERS): cv.All(
            cv.ensure_list(cv.use_id(speaker.Speaker)),
            validate_output_speakers,
        ),
    }
)


async def to_code(config: ConfigType) -> None:
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    await speaker.register_speaker(var, config)

    # WICHTIG: Die Referenzen werden per cg.get_variable aufgelöst. dafür
    # müssen die Kind-Speaker bereits erzeugt sein — deshalb muss der
    # fan_out-Eintrag in der YAML speaker:-Liste HINTER allen Kindern stehen.
    for spk_id in config[CONF_OUTPUT_SPEAKERS]:
        spkr = await cg.get_variable(spk_id)
        cg.add(var.add_output_speaker(spkr))