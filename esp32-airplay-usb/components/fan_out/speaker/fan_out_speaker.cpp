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

  // Ehrliches Rückstoss-Signal: das Minimum dessen, was die Kinder
  // angenommen haben. Bleibt ein Kind 0 (z.B. USB-Karte abgezogen), sieht
  // die Quelle 0 geschrieben und drosselt selbständig.
  size_t accepted_min = length;
  bool any_progress = false;
  for (auto *child : this->children_) {
    const size_t accepted = child->play(data, length, ticks_to_wait);
    if (accepted < accepted_min) accepted_min = accepted;
    if (accepted > 0) any_progress = true;
  }

  if (any_progress && this->state_.load(std::memory_order_relaxed) == speaker::STATE_STOPPED) {
    this->state_.store(speaker::STATE_RUNNING, std::memory_order_relaxed);
  }
  return accepted_min;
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