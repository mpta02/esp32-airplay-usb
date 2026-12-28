#include "fan_out_speaker.h"

#include "esphome/core/log.h"
#include "esphome/core/helpers.h"

#include <cstddef>

namespace esphome::fan_out {

static const char *const TAG = "fan_out";

void FanOutSpeaker::setup() {
  ESP_LOGCONFIG(TAG, "Fan-Out: %u Ausgaenge", (unsigned)this->children_.size());
  if (this->children_.empty()) {
    ESP_LOGE(TAG, "Keine Ausgaenge konfiguriert — output_speakers fehlt?");
    this->status_set_warning();
    return;
  }
  // Each child reports consumed frames via its own callback; forward them all
  // to our callback manager (the speaker_source media player listens there).
  // Multiple children => the player sees each chunk counted once per child;
  // its pending_frames counter is CAS-clamped, so double counting is harmless
  // (progress may be reported slightly early — verified acceptable).
  for (auto *child : this->children_) {
    child->add_audio_output_callback([this](uint32_t frames, int64_t timestamp) {
      this->audio_output_callback_.call(frames, timestamp);
    });
  }
}

void FanOutSpeaker::dump_config() {
  ESP_LOGCONFIG(TAG, "Fan-Out Speaker:");
  ESP_LOGCONFIG(TAG, "  Ausgaenge: %u", (unsigned)this->children_.size());
}

size_t FanOutSpeaker::play(const uint8_t *data, size_t length, TickType_t ticks_to_wait) {
  if (this->children_.empty()) return 0;
  if (length == 0) return 0;

  // Stream-Format lazy an die Kinder weitergeben: die Speaker-Basis
  // (set_audio_stream_info) ist non-virtuell; der media_player setzt das
  // Format nur auf uns. Vor dem ersten Weiterreichen sicherstellen, dass
  // jedes Kind das aktuelle Format kennt (billiger Vergleich pro Aufruf).
  const audio::AudioStreamInfo &info = this->get_audio_stream_info();
  for (auto *child : this->children_) {
    if (child->get_audio_stream_info() != info) {
      child->set_audio_stream_info(info);
    }
  }

  // Rückstoss-Signal an die Quelle: MAXIMUM dessen, was die Kinder angenommen
  // haben (0 nur wenn ALLE Kinder 0 melden). Warum nicht Minimum? Die Kinder
  // sind heterogen: eine abwesende/abgezogene USB-Karte meldet dauerhaft 0
  // (USBAudioSpeaker::play_internal_: !is_running() -> return 0). Mit Minimum-
  // Semantik sah die Quelle dann dauerhaft "0 geschrieben", drosselte selbst
  // (written_bytes_=0, output_drops/late stiegen, Frame-Verwerfung) und der Ton
  // wurde verworfen, obwohl ein anderes Kind (HTTP-Stream) echtes Audio
  // angenommen hatte — beobachtet 2026-12-28 ("Stille Ausgabe" bei fehlender
  // USB-Karte; consumed=0 bei gleichzeitig live steigendem bytes_sent).
  size_t accepted_max = 0;
  for (auto *child : this->children_) {
    const size_t accepted = child->play(data, length, ticks_to_wait);
    if (accepted > accepted_max) accepted_max = accepted;
  }

  if (accepted_max > 0 && this->state_.load(std::memory_order_relaxed) == speaker::STATE_STOPPED) {
    this->state_.store(speaker::STATE_RUNNING, std::memory_order_relaxed);
  }
  return accepted_max;
}

void FanOutSpeaker::start() {
  for (auto *child : this->children_) {
    child->start();
  }
}

void FanOutSpeaker::stop() {
  for (auto *child : this->children_) {
    child->stop();
  }
  this->state_.store(speaker::STATE_STOPPED, std::memory_order_relaxed);
}

void FanOutSpeaker::finish() {
  for (auto *child : this->children_) {
    child->finish();
  }
  // Bewusst KEIN state_-Wechsel hier: finish() heißt "Puffer abspielen und
  // dann idle", der Fan-out bleibt dadurch für is_running() sichtbar
  // consistent zu seinen Kindern (USB-Kind geht selbst auf IDLE).
}

void FanOutSpeaker::drain() {
  for (auto *child : this->children_) {
    child->drain();
  }
  // ROOT-CAUSE-FIX (2026-12-28, Pause/Play-Deadlock): die Basisklasse definiert
  // drain() = finish() = stop() -> State STOPPED. Unser stop() oben hält sich daran,
  // unser drain() bisher NICHT — der Fan-out blieb damit dauerhaft STATE_RUNNING,
  // obwohl die Quelle auf IDLE gewechselt ist (iPad "Pause" sendet ein komplettes
  // RTSP TEARDOWN -> Quelle IDLE -> Orchestrator ruft ps.speaker->drain()).
  //
  // Folge (deadlock, empirisch bestätigt via DIAG-Logs + eingefrorenem
  // HTTP-bytes_sent): SpeakerSourceMediaPlayer::try_execute_play_uri_ wartet auf
  // speaker_played_out() == is_stopped() || is_played_out() (State IDLE ohne
  // Puffer). Bei eigenem State RUNNING ist beides falsch -> PLAY_URI-Kommando
  // bleibt für immer in der Warteschleife hängen (stiller Retry-Loop), play_uri()
  // wird nie aufgerufen -> keine neue Wiedergabe, bis Board-Neustart.
  //
  // Fix: eigenen State auf STOPPED setzen — exakt die Basis-Drain-Semantik.
  // Sicherungen, die das verifizieren:
  //  - FanOutSpeaker::play() (oben in dieser Datei) öffnet bei angenommenen
  //    Daten den State wieder: STOPPED -> RUNNING (bestehender Zweig).
  //  - USBAudioSpeaker::play_internal_ startet sich selbst, wenn nicht
  //    running (is_running() zählt auch STATE_IDLE mit).
  //  - Der Formatwechsel-Pfad im Orchestrator (handle_media_output_) nutzt
  //    is_stopped() gezielt für den Neu-Aufbau — STOPPED ist dort korrekt.
  //  - finish() bleibt bewusst wie dokumentiert (läuft für is_running() weiter).
  // Ein künftiges KI-Modell: diese Drain-/State-Invariante (Jeder State-Übergang
  // des Fan-outs muss die Basis-Semantik von speaker.h halten: drain==stop==STOPPED)
  // vor jeder Änderung bitte erneut gegen speaker.h und
  // speaker_source_media_player.cpp (try_execute_play_uri_) prüfen.
  this->state_.store(speaker::STATE_STOPPED, std::memory_order_relaxed);
}

void FanOutSpeaker::set_pause_state(bool pause_state) {
  for (auto *child : this->children_) {
    child->set_pause_state(pause_state);
  }
}

bool FanOutSpeaker::get_pause_state() const {
  for (auto *child : this->children_) {
    if (child->get_pause_state()) return true;
  }
  return false;
}

bool FanOutSpeaker::has_buffered_data() const {
  for (auto *child : this->children_) {
    if (child->has_buffered_data()) return true;
  }
  return false;
}

void FanOutSpeaker::set_volume(float volume) {
  for (auto *child : this->children_) {
    child->set_volume(volume);
  }
}

float FanOutSpeaker::get_volume() {
  return this->children_.empty() ? speaker::Speaker::get_volume() : this->children_.front()->get_volume();
}

void FanOutSpeaker::set_mute_state(bool mute_state) {
  for (auto *child : this->children_) {
    child->set_mute_state(mute_state);
  }
}

bool FanOutSpeaker::get_mute_state() {
  return this->children_.empty() ? speaker::Speaker::get_mute_state() : this->children_.front()->get_mute_state();
}

}  // namespace esphome::fan_out