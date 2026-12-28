#pragma once

#include "usb_pcm.h"

#include "esphome/components/ring_buffer/ring_buffer.h"
#include "esphome/components/speaker/speaker.h"
#include "esphome/core/component.h"
#include "esphome/core/static_task.h"

#include <esp_err.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <resampler.h>
#include <usb/uac_host.h>
#include <usb/uac2_host.h>

namespace esphome::usb_audio_auto {

// KLICK-FIX (2026-12-28): Resample-Verhältnis live nachstellbar.
// Der ART-Resampler (esp-audio-libs) nutzt das Verhältnis pro Aufruf für den
// Positionsvorschritt (outputOffset += 1/ratio); die Filterbank ist phasenbasiert
// und unabhängig vom Verhältnis (bei Upsampling) -> Live-Änderung ist klick-frei
// und ohne Re-Initialisierung (keine Puffer-Reallokation, kein Leak).
// Damit kann die Eingangsrate der Quelle gemessen und das Verhältnis auf
// Kartenrate/Eingangsrate gestellt werden: Ausgang läuft exakt mit der
// Kartenrate => Treiber-Buffer läuft nie leer => keine Underrun-Klicks.
class AdaptiveResampler : public esp_audio_libs::resampler::Resampler {
 public:
  using esp_audio_libs::resampler::Resampler::Resampler;
  void set_ratio(float r) { this->sample_ratio_ = r; }
  float ratio() const { return this->sample_ratio_; }
};

class AutoUSBSpeaker : public speaker::Speaker, public Component {
 public:
  void setup() override;
  void loop() override;
  float get_setup_priority() const override { return setup_priority::BUS - 1.0f; }

  size_t play(const uint8_t *data, size_t length) override { return this->play(data, length, 0); }
  size_t play(const uint8_t *data, size_t length, TickType_t ticks_to_wait) override;
  void start() override {}
  void stop() override;
  void finish() override {}  // The worker already drains the queued USB audio.
  bool has_buffered_data() const override;
  void set_pause_state(bool paused) override { this->paused_ = paused; }
  bool get_pause_state() const override { return this->paused_; }
  void set_volume(float volume) override;
  float get_volume() override { return this->gain_ / 32768.0f; }
  void set_mute_state(bool muted) override { this->muted_ = muted; }
  bool get_mute_state() override { return this->muted_; }

  bool is_speaker_available() const { return this->available_; }
  const char *connection_status() const;

  // DIAG (Klicks/Aussetzer-Ursache): leichte Atomik-Zaehler, die per
  // status_provider-Lambda (airplay-usb.yaml) ueber /debug.json sichtbar sind.
  // play_dropped_bytes > 0 => Ring lueeft regular ueber (Takt-Drift Quelle>Karte).
  // in/out_frames -> ppm-Drift zwischen Quelle- und Karten-Uhr messbar.
  uint64_t diag_play_requested() const { return this->diag_play_requested_.load(); }
  uint64_t diag_play_dropped() const { return this->diag_play_dropped_.load(); }
  uint32_t diag_ring_high_water() const { return this->diag_ring_high_water_.load(); }
  uint64_t diag_write_timeouts() const { return this->diag_write_timeouts_.load(); }
  uint64_t diag_write_fails() const { return this->diag_write_fails_.load(); }
  uint64_t diag_in_frames() const { return this->diag_in_frames_.load(); }
  uint64_t diag_out_frames() const { return this->diag_out_frames_.load(); }
  uint32_t diag_signal_lost() const { return this->diag_signal_lost_.load(); }
  uint64_t diag_tx_done() const { return this->diag_tx_done_.load(); }
  uint64_t diag_xfer_error() const { return this->diag_xfer_error_.load(); }
  uint64_t diag_silence_fill_frames() const { return this->diag_silence_fill_frames_.load(); }
  // KLICK-FIX: gemessene Eingangsrate der Quelle + aktuell wirksames Verhältnis.
  float diag_source_rate() const { return this->source_rate_ewma_.load(); }
  float diag_ratio() const { return this->applied_ratio_.load(); }
  void diag_reset() {
    this->diag_play_requested_ = 0; this->diag_play_dropped_ = 0;
    this->diag_ring_high_water_ = 0; this->diag_write_timeouts_ = 0;
    this->diag_write_fails_ = 0; this->diag_in_frames_ = 0; this->diag_out_frames_ = 0;
    this->diag_signal_lost_ = 0; this->diag_tx_done_ = 0; this->diag_xfer_error_ = 0;
    this->diag_silence_fill_frames_ = 0;
  }

 protected:
  struct Device {
    uint8_t address;
    uint8_t interface;
    bool uac2;
  };

  static void driver_event_(uint8_t addr, uint8_t iface, uac_host_driver_event_t event, void *arg);
  static void driver_event_2_(uint8_t addr, uint8_t iface, uac2_host_driver_event_t event, void *arg);
  static void device_event_(uac_host_device_handle_t dev, uac_host_device_event_t event, void *arg);
  static void device_event_2_(uac2_host_device_handle_t dev, uac2_host_device_event_t event, void *arg);
  static void worker_(void *arg);
  void run_();
  void connect_(Device device);
  bool close_();
  bool select_uac1_format_();
  bool select_uac2_format_(uint8_t interface);
  bool configure_resampler_();
  void stream_();
  void fill_silence_();  // KLICK-FIX: Stille-Auffüllung bei Session-Lücken (Knacken)
  // KLICK-FIX: füllt den Treiber-Ringbuffer NON-BLOCKING bis Backpressure auf
  // Capacity => Pegel@Capacity => Backpressure hält ihn dauerhaft voll =>
  // keine Underrun-Täler => keine Klicks / kein LED-Blinken der Karte.
  void prefill_driver_();
  void signal_lost_(bool retry = false);
  void clear_input_();
  bool has_unplayed_audio() const override;

  static constexpr size_t INPUT_FRAMES = 128;
  static constexpr size_t RESAMPLED_FRAMES = 576;
  static constexpr size_t WRITE_BUFFER_BYTES = 2304;

  QueueHandle_t devices_{nullptr};
  SemaphoreHandle_t input_lock_{nullptr};
  StaticTask worker_task_;
  std::unique_ptr<ring_buffer::RingBuffer> input_;
  std::unique_ptr<AdaptiveResampler> resampler_;
  uac_host_device_handle_t uac1_{nullptr};
  uac2_host_device_handle_t uac2_{nullptr};
  Format format_{};
  uint8_t rejected_address_{0};
  Device device_{};

  std::atomic<bool> available_{false};
  std::atomic<bool> lost_{false};
  std::atomic<bool> retry_{false};
  std::atomic<bool> negotiating_{false};
  std::atomic<bool> incompatible_{false};
  std::atomic<bool> paused_{false};
  std::atomic<bool> muted_{false};
  std::atomic<uint16_t> gain_{32768};
  std::atomic<uint32_t> generation_{0};
  std::atomic<uint32_t> reported_frames_{0};
  std::atomic<uint32_t> written_at_ms_{0};
  std::atomic<bool> processing_{false};

  // DIAG-Zaehler (siehe public-Accessors oben).
  std::atomic<uint64_t> diag_play_requested_{0};
  std::atomic<uint64_t> diag_play_dropped_{0};
  std::atomic<uint32_t> diag_ring_high_water_{0};
  std::atomic<uint64_t> diag_write_timeouts_{0};
  std::atomic<uint64_t> diag_write_fails_{0};
  std::atomic<uint64_t> diag_in_frames_{0};
  std::atomic<uint64_t> diag_out_frames_{0};
  std::atomic<uint32_t> diag_signal_lost_{0};
  std::atomic<uint64_t> diag_tx_done_{0};
  std::atomic<uint64_t> diag_xfer_error_{0};
  // KLICK-FIX (Knacken): Stille-Füllung während aktiver Session-Lücken.
  std::atomic<uint64_t> diag_silence_fill_frames_{0};
  std::atomic<uint32_t> last_data_ms_{0};  // Zeitstempel letzter Quelldaten (Füll-Logik)
  // KLICK-FIX: worker-lokaler Aktivitäts-Zeitstempel (Nur-Worker-Zugriff).
  // Lücke >=200 ms => Session-(Wieder-)Start => prefill_driver_().
  uint32_t last_stream_data_ms_{0};

  int16_t input_samples_[INPUT_FRAMES * 2]{};
  int16_t resampled_[RESAMPLED_FRAMES * 2]{};
  uint8_t output_[WRITE_BUFFER_BYTES]{};
  uint32_t resampler_generation_{0};

  // KLICK-FIX Takt-Regelung (nur Worker-Task, ausser die beiden Atomics:
  // die liest das Main-Task ueber die Diag-Accessors):
  uint32_t rate_window_start_ms_{0};
  // KRITISCH: Der Regler muss die EXOGENE Quellenrate messen (Delta
  // diag_play_requested_ = Original-Anfragen der Quelle, unabhaengig von uns),
  // NICHT die endogene Resampler-Verbrauchsrate (diag_in_frames_)! Grund:
  // Verbrauch = 48000/ratio (durch Write-Pacing erzwungen), also ist
  // ratio = 48000/Verbrauch eine TAUTOLOGIE -> jeder beliebige ratio-Wert ist
  // ein fester Punkt, ohne Störgrösse rastet der Regler nach Stop/Pause auf
  // einen falschen Wert ein (beobachtet: 1.4425 statt 1.0884 => Tonhoehe
  // +5 Halbtöne + Ring läuft über => Klicks). play_requested ist exogen
  // (Quellen-Uhr) => stabiler Fixpunkt ratio = 48000/S_q => Verbrauch = S_q
  // => Ring stabil, Tonhöhe korrekt.
  uint64_t rate_window_play_bytes_{0};
  std::atomic<float> source_rate_ewma_{0.0f};
  std::atomic<float> applied_ratio_{0.0f};
};

}  // namespace esphome::usb_audio_auto
