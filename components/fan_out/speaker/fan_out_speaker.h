#pragma once

// fan_out — Multi-Output-Speaker (Fan-out) für ESPHome auf dem ESP32-S3.
//
//Spielt denselben Audio-Stream gleichzeitig an mehrere Ausgänge (Kinder)
//weiter, z.B. physische USB-Soundkarte UND HTTP-Stream-Gateway.
//
//Warum diese Component existiert:
//  - Ein speaker_source media_player hat genau EINEN Pipeline-Speaker
//    (ps.speaker). Zwei media_player mit derselben Quelle überschreiben
//    sich gegenseitig (media_source::MediaSource hat einen einzelnen
//    listener_; set_listener überschreibt).
//  - deshalb: EIN media_player auf den Fan-out; der Fan-out ist selbst ein
//    speaker::Speaker und verteilt play()/start()/stop()/finish()/drain()/
//    Volume/Mute an alle Kinder.
//
//Thread-Hinweise:
//  - play() wird vom Dekode-Task der Quelle aufgerufen (nicht aus dem
//    Main-Loop). Alle Kinder bekommen dasselbe Tick-Budget; die Rückgabe
//    ist das MAXIMUM dessen, was die Kinder angenommen haben (0 nur wenn alle
//    Kinder 0 melden). Bewusst kein Minimum: heterogene Kinder — eine abwesende
//    USB-Karte meldet dauerhaft 0 und darf einen aktiven Ausgang (HTTP-Stream)
//    nicht stilllegen (siehe "Stille Ausgabe"-Diagnose 2026-12-28).
//  - Stream-Format: die Speaker-Basis setzt das Format nur auf dem
//    Fan-out selbst (set_audio_stream_info ist NON-VIRTUELL). Der Fan-out
//    gibt das Format deshalb lazy in play() an alle Kinder weiter.
//  - Zustands-Callback (add_audio_output_callback): jedes Kind meldet
//    verbrauchte Frames; der Fan-out leitet alles an den eigenen
//    Callback-Manager weiter. Der media_player zählt mit pending_frames
//    (CAS, underflow-gesichert) nur herab — doppelte Frames durch mehrere
//    Kinder sind daher harmlos (höchstens etwas zu früh gemeldeter
//    Fortschritt).
//
//Hinweis für künftige KI-Modelle/Agenten: Teil des Repos
//mpta02/esp32-airplay-usb. Vor Build/Flash Stand mit Remote abgleichen.

#include "esphome/components/audio/audio.h"
#include "esphome/components/speaker/speaker.h"
#include "esphome/core/component.h"

#include <vector>

namespace esphome::fan_out {

class FanOutSpeaker : public speaker::Speaker, public Component {
 public:
  FanOutSpeaker() = default;

  void setup() override;
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::LATE; }

  /// Registert einen Ausgang (Reihenfolge = Forward-Reihenfolge).
  /// Wird nur during Codegen-/Setup-Zeit aufgerufen, nie concurrent.
  void add_output_speaker(speaker::Speaker *spk) { this->children_.push_back(spk); }
  size_t get_output_speaker_count() const { return this->children_.size(); }

  // ----- speaker::Speaker ------------------------------------------------
  size_t play(const uint8_t *data, size_t length, TickType_t ticks_to_wait) override;
  size_t play(const uint8_t *data, size_t length) override { return this->play(data, length, 0); }
  void start() override;
  void stop() override;
  void finish() override;
  void drain() override;
  void set_pause_state(bool pause_state) override;
  bool get_pause_state() const override;
  bool has_buffered_data() const override;
  void set_volume(float volume) override;
  float get_volume() override;
  void set_mute_state(bool mute_state) override;
  bool get_mute_state() override;

 protected:
  std::vector<speaker::Speaker *> children_;
};

}  // namespace esphome::fan_out