#include "usb_audio_auto.h"

#include "esphome/core/hal.h"
#include "esphome/core/log.h"

#include <algorithm>
#include <array>
#include <math.h>
#include <esp_timer.h>
#include <usb/usb_host.h>
#include <vector>

#include "fw_version.h"  // Generiert von scripts/alpha_release.py (VERSION + Git-Tag)

namespace esphome::usb_audio_auto {

static const char *const TAG = "usb_audio_auto";
// KLICK-FIX: 65536 B = 64 KiB = 341 ms bei 48 kHz/16-Bit/Stereo (192000 B/s).
// Nutzer-Vorgabe: Puffer 200-800 ms Latenz, KEINE variable Abspielrate;
// Puffer eine Zweierpotenz hoeher stellen (49152 -> 65536) auf Wunsch des Nutzers.
// Grosser Treiberpuffer + Vorfuellen (connect_) => dauerhafte Margin,
// die Karte hungert nie (keine Underrun-Klicks, kein LED-Blinken).
static constexpr uint32_t DRIVER_BUFFER_BYTES = 65536;
static constexpr uint32_t WRITE_TIMEOUT_MS = 20;
static constexpr uint32_t PLAYOUT_MS = 65;

struct Candidate {
  Format format;
  bool continuous;
};

static void add_candidate(std::vector<Candidate> &candidates, Format format, bool continuous, bool uac2 = false) {
  // For UAC1, the driver selects the last matching discrete alt or the first
  // matching range. Keep its actual slot width, even if a different alt fits.
  for (auto &candidate : candidates) {
    if (candidate.format.same_request(format)) {
      if ((!uac2 && !candidate.continuous) || (uac2 && format.fits() && !candidate.format.fits()))
        candidate = {format, continuous};
      return;
    }
  }
  candidates.push_back({format, continuous});
}

static void add_range(std::vector<Candidate> &candidates, Format format, uint32_t low, uint32_t high,
                      uint32_t step, bool uac2 = false) {
  for (const uint32_t rate : PREFERRED_RATES) {
    if (supports_rate(rate, low, high, step)) {
      format.rate = rate;
      add_candidate(candidates, format, true, uac2);
    }
  }
  if (low >= 8000 && low <= high) {
    format.rate = low;
    add_candidate(candidates, format, true, uac2);
  }
}

static void sort_candidates(std::vector<Candidate> &candidates) {
  std::stable_sort(candidates.begin(), candidates.end(),
                   [](const Candidate &a, const Candidate &b) { return format_rank(a.format) < format_rank(b.format); });
}

void AutoUSBSpeaker::setup() {
  // Versionierung: jeder auf dem Gerät laufende Stand ist ein GitHub-Tag (v<VERSION>).
  ESP_LOGI(TAG, "Firmware %s", FW_VERSION);
  // KLICK-FIX (Knacken): 64-KB-Ring (≈373 ms bei 44,1 kHz/16 Bit/Stereo) statt 12 KB.
  // Der 12-KB-Ring lief beim Test auf 95,8 % High-Water + Drops => Jitter-Bursts
  // der Quelle wurden nicht abgepuffert. 64 KB nehmen Burst-Lücken auf.
  this->input_ = ring_buffer::RingBuffer::create(65536);
  this->input_lock_ = xSemaphoreCreateMutex();
  this->devices_ = xQueueCreate(24, sizeof(Device));
  if (this->input_ == nullptr || this->input_lock_ == nullptr || this->devices_ == nullptr ||
      !this->worker_task_.create(&AutoUSBSpeaker::worker_, "usb_audio_play", 7168, this, 6, false)) {
    ESP_LOGE(TAG, "Cannot allocate USB audio worker");
    this->mark_failed();
    return;
  }

  const uac_host_driver_config_t uac1 = {
      .create_background_task = true, .task_priority = 19, .stack_size = 4096, .core_id = 0,
      .callback = &AutoUSBSpeaker::driver_event_, .callback_arg = this,
  };
  const uac2_host_driver_config_t uac2 = {
      .create_background_task = true, .task_priority = 19, .stack_size = 4096, .core_id = 0,
      .callback = &AutoUSBSpeaker::driver_event_2_, .callback_arg = this,
  };
  const esp_err_t error1 = uac_host_install(&uac1);
  const esp_err_t error2 = uac2_host_install(&uac2);
  ESP_LOGI(TAG, "USB audio playback host: UAC1=%s UAC2=%s", esp_err_to_name(error1), esp_err_to_name(error2));
  if (error1 != ESP_OK && error2 != ESP_OK)
    this->mark_failed();
}

void AutoUSBSpeaker::loop() {
  // DIAG (Nachtrag 13): periodischer USB-Bus-Zustandsprobe, trennt
  // "Enumeration scheitert auf Bus-Ebene" von "UAC-Treiber filtert Gerät raus".
  static uint32_t last_probe = 0;
  static uint32_t last_diag = 0;
  if (millis() - last_diag >= 5000) {
    last_diag = millis();
    // DIAG (Klicks/Aussetzer): Fuellstand-High-Water, play()-Drops, Write-Fehler,
    // Resampler-Verhältnis inppm (SOLL 48000/44100). Nullzaehler => keine Drops.
    const uint64_t in_f = this->diag_in_frames_.load();
    const uint64_t out_f = this->diag_out_frames_.load();
    const double ratio_ppm = in_f != 0 ? ((double)out_f / (double)in_f / (48000.0 / 44100.0) - 1.0) * 1e6 : 0.0;
    ESP_LOGI(TAG, "DIAG audio: ring_hiw=%u play_req=%llu dropped=%llu write_to=%llu write_fail=%llu lost=%u ratio_ppm=%.1f src_rate=%.1f verhaeltnis=%.6f tx_done=%llu",
             (unsigned)this->diag_ring_high_water_.load(), (unsigned long long)this->diag_play_requested_.load(),
             (unsigned long long)this->diag_play_dropped_.load(), (unsigned long long)this->diag_write_timeouts_.load(),
             (unsigned long long)this->diag_write_fails_.load(), (unsigned)this->diag_signal_lost_.load(), ratio_ppm,
             this->source_rate_ewma_.load(), this->applied_ratio_.load(), (unsigned long long)this->diag_tx_done_.load());
  }
  if (millis() - last_probe >= 5000) {
    last_probe = millis();
    uint8_t addrs[16];
    int count = 0;
    const esp_err_t err = usb_host_device_addr_list_fill(sizeof(addrs), addrs, &count);
    if (err == ESP_OK) {
      char list[80];
      int off = 0;
      for (int i = 0; i < count && off < (int)sizeof(list) - 4; ++i)
        off += snprintf(list + off, sizeof(list) - off, "%s%u", i ? "," : "", addrs[i]);
      ESP_LOGI(TAG, "DIAG bus: %d Gerät(e): %s", count, list);
    } else {
      ESP_LOGW(TAG, "DIAG bus: addr_list_fill: %s", esp_err_to_name(err));
    }
  }
  if (uint32_t frames = this->reported_frames_.exchange(0); frames != 0)
    this->audio_output_callback_.call(frames, esp_timer_get_time());
  auto state = speaker::STATE_RUNNING;
  if (!this->has_unplayed_audio())
    this->state_.compare_exchange_strong(state, speaker::STATE_IDLE);
}

void AutoUSBSpeaker::driver_event_(uint8_t addr, uint8_t iface, uac_host_driver_event_t event, void *arg) {
  ESP_LOGI(TAG, "DIAG UAC1 driver-event: addr=%u iface=%u event=%d", addr, iface, (int)event);
  if (event == UAC_HOST_DRIVER_EVENT_TX_CONNECTED) {
    auto *self = static_cast<AutoUSBSpeaker *>(arg);
    const Device device{addr, iface, false};
    xQueueSend(self->devices_, &device, 0);
  }
}

void AutoUSBSpeaker::driver_event_2_(uint8_t addr, uint8_t iface, uac2_host_driver_event_t event, void *arg) {
  ESP_LOGI(TAG, "DIAG UAC2 driver-event: addr=%u iface=%u event=%d", addr, iface, (int)event);
  if (event == UAC2_HOST_DRIVER_EVENT_TX_CONNECTED) {
    auto *self = static_cast<AutoUSBSpeaker *>(arg);
    const Device device{addr, iface, true};
    xQueueSend(self->devices_, &device, 0);
  }
}

void AutoUSBSpeaker::device_event_(uac_host_device_handle_t, uac_host_device_event_t event, void *arg) {
  auto *self = static_cast<AutoUSBSpeaker *>(arg);
  // DIAG (Klicks): TX_DONE feuert, wenn der Treiber-Ringbuffer <= threshold
  // (default 25 % = 2048 B) faellt bzw. leer ist => Karten-Uhr hungert
  // schneller als die Quelle liefert (Takt-Drift). Standerate zaehlen!
  if (event == UAC_HOST_DEVICE_EVENT_TX_DONE)
    self->diag_tx_done_.fetch_add(1);
  else if (event == UAC_HOST_DEVICE_EVENT_TRANSFER_ERROR)
    self->diag_xfer_error_.fetch_add(1);
  else if (event == UAC_HOST_DRIVER_EVENT_DISCONNECTED)  // TREIBER-TYPO: heißt so im UAC1-Enum!
    self->signal_lost_();
}

void AutoUSBSpeaker::device_event_2_(uac2_host_device_handle_t, uac2_host_device_event_t event, void *arg) {
  auto *self = static_cast<AutoUSBSpeaker *>(arg);
  if (event == UAC2_HOST_DEVICE_EVENT_TX_DONE)
    self->diag_tx_done_.fetch_add(1);
  else if (event == UAC2_HOST_DEVICE_EVENT_TRANSFER_ERROR)
    self->diag_xfer_error_.fetch_add(1);
  else if (event == UAC2_HOST_DEVICE_EVENT_DISCONNECTED)
    self->signal_lost_();
  else if (event == UAC2_HOST_DEVICE_EVENT_STREAM_ERROR)
    self->signal_lost_(true);
}

void AutoUSBSpeaker::signal_lost_(bool retry) {
  this->diag_signal_lost_.fetch_add(1);
  this->retry_ = retry;
  this->lost_ = true;
  this->available_ = false;
  xTaskNotifyGive(this->worker_task_.get_handle());
}

void AutoUSBSpeaker::worker_(void *arg) { static_cast<AutoUSBSpeaker *>(arg)->run_(); }

void AutoUSBSpeaker::run_() {
  while (true) {
    if (this->uac1_ == nullptr && this->uac2_ == nullptr) {
      Device device{};
      if (xQueueReceive(this->devices_, &device, pdMS_TO_TICKS(500)) == pdTRUE) {
        this->connect_(device);
      } else if (this->rejected_address_ != 0) {
        std::array<uint8_t, 127> addresses{};
        int count = 0;
        if (usb_host_device_addr_list_fill(addresses.size(), addresses.data(), &count) == ESP_OK &&
            std::find(addresses.begin(), addresses.begin() + count, this->rejected_address_) ==
                addresses.begin() + count) {
          this->rejected_address_ = 0;
          this->incompatible_ = false;
        }
      }
    } else if (this->lost_ || !this->available_) {
      if (!this->close_()) {
        vTaskDelay(pdMS_TO_TICKS(200));
      } else if (this->retry_.exchange(false)) {
        // Start fresh after a stalled device. A queued attach takes priority.
        vTaskDelay(pdMS_TO_TICKS(500));
        if (uxQueueMessagesWaiting(this->devices_) == 0)
          this->connect_(this->device_);
      }
    } else {
      this->stream_();
    }
  }
}

void AutoUSBSpeaker::connect_(Device device) {
  this->lost_ = false;
  this->retry_ = false;
  this->negotiating_ = true;
  this->device_ = device;
  esp_err_t result;
  bool selected = false;
  if (device.uac2) {
    const uac2_host_device_config_t config = {
        .addr = device.address, .iface_num = device.interface, .buffer_size = DRIVER_BUFFER_BYTES,
        // DIAG (Klicks): threshold=1 => TX_DONE feuert nur wenn der Treiber-Buffer
        // LEER ist (<=1 B) -> zaehlt echte Underruns/Bus-Luecken direkt.
        .buffer_threshold = 1, .callback = &AutoUSBSpeaker::device_event_2_, .callback_arg = this,
    };
    result = uac2_host_device_open(&config, &this->uac2_);
    if (result == ESP_OK)
      selected = this->select_uac2_format_(device.interface);
  } else {
    const uac_host_device_config_t config = {
        .addr = device.address, .iface_num = device.interface, .buffer_size = DRIVER_BUFFER_BYTES,
        // DIAG (Klicks): threshold=1 => TX_DONE = Underrun-Zaeler (siehe oben).
        .buffer_threshold = 1, .callback = &AutoUSBSpeaker::device_event_, .callback_arg = this,
    };
    result = uac_host_device_open(&config, &this->uac1_);
    if (result == ESP_OK)
      selected = this->select_uac1_format_();
  }

  if (selected && !this->lost_ && this->configure_resampler_()) {
    this->incompatible_ = false;
    this->rejected_address_ = 0;
    this->available_ = true;
    if (this->lost_)
      this->available_ = false;
    ESP_LOGI(TAG, "UAC%u addr=%u iface=%u: %lu Hz, %u channels, %u valid bits in %u bytes",
             device.uac2 ? 2 : 1, device.address, device.interface, (unsigned long) this->format_.rate,
             this->format_.channels, this->format_.bits, this->format_.slot_bytes);
    // KLICK-FIX: Treiberpuffer vorfüllen (harmlos; die verlässliche Margin
    // erzeugt der gap-getriggerte Neustart-Prefill in stream_()).
    this->prefill_driver_();
  } else if (!this->lost_ && result == ESP_OK) {
    this->rejected_address_ = device.address;
    this->incompatible_ = true;
    ESP_LOGW(TAG, "UAC%u addr=%u iface=%u: no usable PCM playback mode",
             device.uac2 ? 2 : 1, device.address, device.interface);
  } else if (!this->lost_) {
    ESP_LOGD(TAG, "UAC%u addr=%u iface=%u open: %s", device.uac2 ? 2 : 1, device.address,
             device.interface, esp_err_to_name(result));
  }
  this->negotiating_ = false;
}

bool AutoUSBSpeaker::select_uac1_format_() {
  uac_host_dev_info_t info{};
  if (uac_host_get_device_info(this->uac1_, &info) != ESP_OK)
    return false;

  std::vector<Candidate> candidates;
  for (unsigned index = 1; index <= info.iface_alt_num; ++index) {
    uac_host_dev_alt_param_t alt{};
    if (uac_host_get_device_alt_param(this->uac1_, index, &alt) != ESP_OK)
      continue;
    Format format{0, alt.channels, alt.bit_resolution, alt.subframe_size};
    if (alt.sample_freq_type == 0) {
      add_range(candidates, format, alt.sample_freq_lower, alt.sample_freq_upper, 0);
    } else {
      const auto count = std::min<unsigned>(alt.sample_freq_type, UAC_FREQ_NUM_MAX);
      for (unsigned i = 0; i < count; ++i) {
        format.rate = alt.sample_freq[i];
        add_candidate(candidates, format, false);
      }
    }
  }
  sort_candidates(candidates);
  for (const auto &candidate : candidates) {
    const auto &format = candidate.format;
    if (this->lost_)
      break;
    if (!format.fits())
      continue;
    const uac_host_stream_config_t config = {
        .channels = format.channels, .bit_resolution = format.bits, .sample_freq = format.rate,
    };
    if (uac_host_device_start(this->uac1_, &config) == ESP_OK) {
      this->format_ = format;
      return true;
    }
  }
  return false;
}

bool AutoUSBSpeaker::select_uac2_format_(uint8_t interface) {
  auto info = std::make_unique<uac2_device_info_t>();
  if (uac2_host_device_get_info(this->uac2_, info.get()) != ESP_OK)
    return false;

  // DIAG (Nachtrag 13): Deskriptor-Dump, um die Format-Negotiation pruefbar zu machen.
  ESP_LOGI(TAG, "DIAG UAC2 addr=%u event_iface=%u num_as_ifaces=%u",
           this->device_.address, interface, info->num_as_ifaces);
  for (uint8_t index = 0; index < info->num_as_ifaces; ++index) {
    const auto &alt = info->as_ifaces[index];
    ESP_LOGI(TAG, "DIAG UAC2 as_iface[%u]: iface_num=%u ep_addr=0x%02X max_pkt=%u "
                  "nr_channels=%u bits=%u sub_slot=%u",
             index, alt.interface_num, alt.ep_addr, alt.ep_max_packet_size,
             alt.nr_channels, alt.bit_resolution, alt.sub_slot_size);
  }

  uac2_sample_rate_range_t ranges[UAC2_MAX_SAMPLE_RATE_RANGES]{};
  uint8_t count = UAC2_MAX_SAMPLE_RATE_RANGES;
  const bool have_ranges = uac2_host_device_get_sample_rate_range(this->uac2_, ranges, &count) == ESP_OK && count != 0;
  ESP_LOGI(TAG, "DIAG UAC2 ranges: have=%u count=%u", have_ranges ? 1u : 0u, (unsigned)count);
  for (uint8_t i = 0; i < count; ++i)
    ESP_LOGI(TAG, "DIAG UAC2 range[%u]: %lu-%lu step=%lu",
             i, (unsigned long)ranges[i].min, (unsigned long)ranges[i].max, (unsigned long)ranges[i].res);

  std::vector<Candidate> candidates;
  for (uint8_t index = 0; index < info->num_as_ifaces; ++index) {
    const auto &alt = info->as_ifaces[index];
    if (alt.interface_num != interface || alt.ep_addr == 0 || (alt.ep_addr & 0x80) != 0 ||
        alt.ep_max_packet_size > DEVICE_EP_MAX_PACKET_BYTES) {
      ESP_LOGI(TAG, "DIAG UAC2 as_iface[%u] verworfen (iface=%u ep=0x%02X mps=%u)", index,
               alt.interface_num, alt.ep_addr, alt.ep_max_packet_size);
      continue;
    }
    Format format{0, alt.nr_channels, alt.bit_resolution, alt.sub_slot_size};
    if (have_ranges) {
      // Also try advertised nonstandard rates. Respect stepped clock ranges.
      for (uint8_t i = 0; i < count; ++i)
        add_range(candidates, format, ranges[i].min, ranges[i].max, ranges[i].res, true);
    } else {
      for (const uint32_t rate : PREFERRED_RATES) {
        format.rate = rate;
        add_candidate(candidates, format, false, true);
      }
    }
  }
  sort_candidates(candidates);
  ESP_LOGI(TAG, "DIAG UAC2 Kandidaten nach Filter: %u", (unsigned)candidates.size());

  for (const auto &candidate : candidates) {
    const auto &format = candidate.format;
    if (this->lost_)
      break;
    if (!format.fits()) {
      ESP_LOGI(TAG, "DIAG UAC2 Kandidat fits()=false: %lu Hz/%u ch/%u bit/%u byte",
               (unsigned long)format.rate, format.channels, format.bits, format.slot_bytes);
      continue;
    }
    const uac2_host_stream_config_t config = {
        .channels = format.channels, .bit_resolution = format.bits, .sample_freq = format.rate, .flags = 0,
    };
    if (uac2_host_device_start(this->uac2_, &config) != ESP_OK) {
      ESP_LOGI(TAG, "DIAG UAC2 start fehlgeschlagen fuer %lu Hz/%u ch", (unsigned long)format.rate, format.channels);
      continue;
    }
    uac2_host_stream_info_t active{};
    if (uac2_host_device_get_stream_info(this->uac2_, &active) != ESP_OK)
      return false;
    this->format_ = {active.sample_freq, active.channels, active.bit_resolution, active.sub_slot_size};
    return this->format_.fits();
  }
  return false;
}

bool AutoUSBSpeaker::configure_resampler_() {
  this->resampler_.reset();
  this->resampler_generation_ = this->generation_;
  // USER-VORGABE: FIXE Rate — Messfenster nur noch Diagnostik, kein Nachregeln.
  this->rate_window_start_ms_ = 0;
  this->rate_window_play_bytes_ = 0;
  this->source_rate_ewma_.store(0.0f);
  if (this->format_.rate == SOURCE_RATE) {
    this->applied_ratio_.store(1.0f);  // Diagnostik: 1:1, kein Resampling nötig
    return true;
  }

  namespace sinc = esp_audio_libs::resampler;
  this->resampler_ = std::make_unique<AdaptiveResampler>(INPUT_FRAMES * 2, RESAMPLED_FRAMES * 2);
  sinc::ResamplerConfiguration config = {
      .source_sample_rate = static_cast<float>(SOURCE_RATE),
      .target_sample_rate = static_cast<float>(this->format_.rate),
      .source_bits_per_sample = 16,
      .target_bits_per_sample = 16,
      .channels = 2,
      .use_pre_or_post_filter = this->format_.rate < SOURCE_RATE,
      .subsample_interpolate = false,
      .number_of_taps = 16,
      .number_of_filters = 32,
  };
  if (this->resampler_->initialize(config)) {
    // FIXES Sollverhältnis (Kartenrate/SOURCE_RATE), wird nie wieder changed.
    this->applied_ratio_.store((float)this->format_.rate / (float)SOURCE_RATE);
    ESP_LOGI(TAG, "Resampler fix konfiguriert: %lu Hz -> %lu Hz (ratio=%.6f)",
             (unsigned long)SOURCE_RATE, (unsigned long)this->format_.rate, this->applied_ratio_.load());
    return true;
  }
  this->resampler_.reset();
  this->applied_ratio_.store(0.0f);
  ESP_LOGE(TAG, "Cannot initialize USB audio resampler");
  return false;
}

void AutoUSBSpeaker::stream_() {
  if (this->paused_) {
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
    return;
  }

  xSemaphoreTake(this->input_lock_, portMAX_DELAY);
  const uint32_t generation = this->generation_;
  const size_t bytes_read = this->input_->read(this->input_samples_, sizeof(this->input_samples_));
  const size_t frames = bytes_read / SOURCE_FRAME_BYTES;
  this->processing_ = frames != 0;
  // DIAG: High-Water des 64-KB-Rings (Fuellstand direkt nach dem Abgreifen).
  const uint32_t hiw = (uint32_t)this->input_->available();
  uint32_t prev = this->diag_ring_high_water_.load();
  while (hiw > prev && !this->diag_ring_high_water_.compare_exchange_weak(prev, hiw)) {
  }
  xSemaphoreGive(this->input_lock_);

  // KLICK-FIX (Knacken): Session-(Wieder-)Start erkenonen: Lücke >=200 ms
  // (Pause/Stop/Verbindung) => Treiberpegel ist sicher auf 0 abgeklungen =>
  // Puffer NON-BLOCKING bis Backpressure vorfüllen => Pegel@Capacity =>
  // Backpressure hält den Pegel danach dauerhaft voll (Produktion=Verbrauch,
  // keine variable Abspielrate!) => keine Underrun-Täler => keine Klicks.
  if (frames != 0) {
    const uint32_t now_ms = millis();
    if (this->last_stream_data_ms_ == 0 || now_ms - this->last_stream_data_ms_ >= 200)
      this->prefill_driver_();
    this->last_stream_data_ms_ = now_ms;
  }

  if (frames == 0) {
    // KLICK-FIX: Lücke (Pause/Stop/Start) => Takt-Messfenster zurücksetzen,
    // sonst überspannt das nächste Fenster die Lücke (S zu klein => ratio zu hoch).
    this->rate_window_start_ms_ = 0;
    // KLICK-FIX (Knacken): Solange die Quelle aktiv ist, Stille nachliefern,
    // damit Treiber-Puffer/Karte NIE hungern (tx_done lief auf 653/s => der
    // Treiber-Puffer war chronisch leer => Underrun-Klicks + LED-Blinken).
    this->fill_silence_();
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
    return;
  }

  // USER-VORGABE (2026-12-28/29): FIXE Sample Rate Conversion nach Sollvorgabe —
  // KEINE variable Abspielrate! Das Resample-Verhältnis steht einmalig fix in
  // configure_resampler_() (Kartenrate/SOURCE_RATE) und wird hier nicht mehr
  // nachgeregelt. Die alte adaptive Takt-Regelung (set_ratio alle 2 s) war eine
  // versteckte variable Abspielrate und die Ursache der vom Nutzer gehörteten
  // Tonhöhen-Wackel (Ratio pendelte 1,0884..1,1020 ≈ ±0,6 %). Entfernt.
  // Die Quellenraten-Messung bleibt als REINE DIAGNOSTIK (debug.json source_rate).
  if (this->resampler_ != nullptr) {
    const uint32_t now = millis();
    if (this->rate_window_start_ms_ == 0) {
      this->rate_window_start_ms_ = now;
      this->rate_window_play_bytes_ = this->diag_play_requested_.load();
    } else if (now - this->rate_window_start_ms_ >= 2000) {
      const uint64_t req_total = this->diag_play_requested_.load();
      const double dt = (now - this->rate_window_start_ms_) / 1000.0;
      const float s_meas = (float)((double)(req_total - this->rate_window_play_bytes_) / dt / (double)SOURCE_FRAME_BYTES);
      const float s_prev = this->source_rate_ewma_.load();
      const float s_ewma = (s_prev == 0.0f) ? s_meas : (0.5f * s_meas + 0.5f * s_prev);
      this->source_rate_ewma_.store(s_ewma);
      this->rate_window_start_ms_ = now;
      this->rate_window_play_bytes_ = req_total;
      // DIAGNOSTIK ONLY — bewusst KEIN set_ratio() mehr (User-Vorgabe: fixe Rate).
      (void)s_ewma;
    }
  }

  if (generation != this->resampler_generation_ && !this->configure_resampler_()) {
    this->processing_ = false;
    this->signal_lost_();
    return;
  }

  const size_t frame_bytes = this->format_.frame_bytes();
  size_t offset = 0;
  while (offset < frames && generation == this->generation_ && this->available_ && !this->paused_) {
    const int16_t *samples = this->input_samples_ + offset * 2;
    size_t consumed = std::min(frames - offset, sizeof(this->output_) / frame_bytes);
    size_t produced = consumed;
    if (this->resampler_ != nullptr) {
      const auto resampled = this->resampler_->resample(
          reinterpret_cast<const uint8_t *>(samples), reinterpret_cast<uint8_t *>(this->resampled_),
          frames - offset, std::min(RESAMPLED_FRAMES, sizeof(this->output_) / frame_bytes), -3);
      consumed = resampled.frames_used;
      produced = resampled.frames_generated;
      samples = this->resampled_;
      if (consumed == 0 && produced == 0) {
        ESP_LOGW(TAG, "USB audio resampler made no progress");
        this->signal_lost_();
        break;
      }
    }
    this->diag_in_frames_.fetch_add(consumed);
    this->diag_out_frames_.fetch_add(produced);
    offset += consumed;
    if (produced == 0)
      continue;
    pack_pcm(samples, produced, this->format_, this->muted_ ? 0 : this->gain_.load(), this->output_);
    const size_t bytes = produced * frame_bytes;
    esp_err_t written = ESP_ERR_TIMEOUT;
    for (unsigned attempt = 0; attempt < 3 && written == ESP_ERR_TIMEOUT && generation == this->generation_ &&
                               this->available_ && !this->paused_; ++attempt) {
      written = this->uac2_ != nullptr
                    ? uac2_host_device_write(this->uac2_, this->output_, bytes, WRITE_TIMEOUT_MS)
                    : uac_host_device_write(this->uac1_, this->output_, bytes, WRITE_TIMEOUT_MS);
      if (written == ESP_ERR_TIMEOUT)
        this->diag_write_timeouts_.fetch_add(1);
    }
    if (written != ESP_OK && written != ESP_ERR_TIMEOUT)
      this->diag_write_fails_.fetch_add(1);
    if (written == ESP_OK && generation == this->generation_) {
      this->written_at_ms_ = millis();
      this->reported_frames_.fetch_add(consumed);
    } else if (written == ESP_ERR_TIMEOUT) {
      // KLICK-FIX: Backpressure, kein Fehler! Treiber-Buffer voll (Karte langsamer
      // als unsere Produktion). Chunk überspringen; die Drosselung wirkt von selbst,
      // sobald der Buffer wieder Platz hat. Kein signal_lost (würde reconnect-loopen).
      // (Zähler erfolgt schon pro Versuch im Retry-Loop oben.)
    } else if (written != ESP_OK && generation == this->generation_ && this->available_ && !this->paused_) {
      ESP_LOGW(TAG, "USB audio write failed: %s", esp_err_to_name(written));
      this->signal_lost_(true);
    }
  }
  this->processing_ = false;
}

// KLICK-FIX (Knacken 2026-12-28): Stille-Auffüllung, solange die Quelle aktiv ist.
// Wenn die Ring-Queue leer ist (Jitter-Burst der Quelle), würde der Treiber-Puffer
// auf 0 fallen => Underrun => Klick + LED-Blinken der Karte (Zähler tx_done:
// 653/s beobachtet). Diese Füllung hält den Treiber-Puffer gefüllt (bis zur
// Backpressure), damit die Karte NIE hungert; Lücken werden so zu harmlosen
// Stillen-Aussettern statt zu Klicks. Läuft nur <2 s nach letzten Quelldaten
// (Session aktiv); bei Pause/Stop füllt das nicht endlos.
// KLICK-FIX (Knacken): Füllt den Treiber-Ringbuffer (65536 B = 341 ms bei
// 48 kHz/16-Bit/Stereo) NON-BLOCKING bis zur Backpressure => Pegel@Capacity.
// Danach hält die Backpressure (Write blockiert => Produktion wird auf
// Kartenrate gedrosselt) den Pegel dauerhaft bei Capacity: Der Pegel pendelt
// nie mehr marginlos gegen 0 => die Karte hungert nie => keine Underrun-
// Klicks, kein LED-Blinken. Wird getriggert bei Session-Start/-Fortsetzung
// nach Lücke >=200 ms (siehe stream_()).
void AutoUSBSpeaker::prefill_driver_() {
  if (!this->available_ || this->format_.rate == 0)
    return;
  std::fill(this->output_, this->output_ + WRITE_BUFFER_BYTES, 0);
  unsigned prefilled = 0;
  for (unsigned i = 0; i < 64; ++i) {
    // timeout=0 => non-blocking: voll => Fehler => Schleife endet sofort.
    const esp_err_t w = this->uac2_ != nullptr
                            ? uac2_host_device_write(this->uac2_, this->output_, WRITE_BUFFER_BYTES, 0)
                            : uac_host_device_write(this->uac1_, this->output_, WRITE_BUFFER_BYTES, 0);
    if (w != ESP_OK)
      break;
    prefilled += WRITE_BUFFER_BYTES;
  }
  ESP_LOGD(TAG, "KLICK-FIX: Treiberpuffer vorgefüllt: %u B", prefilled);
}

void AutoUSBSpeaker::fill_silence_() {
  if (this->paused_ || !this->available_)
    return;
  if (this->format_.rate == 0 || millis() - this->last_data_ms_.load() > 2000)
    return;  // Session inaktiv (Stop/Pause >2 s) => keine Füllung.
  const size_t frame_bytes = this->format_.frame_bytes();
  if (frame_bytes == 0)
    return;
  size_t chunk_frames = std::max<size_t>(1, this->format_.rate / 100);  // 10 ms Kartenrate
  chunk_frames = std::min(chunk_frames, sizeof(this->output_) / frame_bytes);
  const size_t bytes = chunk_frames * frame_bytes;
  std::fill(this->output_, this->output_ + bytes, 0);
  // Füllt, bis der Treiber-Puffer die Backpressure ausübt (write blockiert => voll).
  for (unsigned i = 0; i < 16; ++i) {
    esp_err_t written = ESP_ERR_TIMEOUT;
    for (unsigned attempt = 0; attempt < 3 && written == ESP_ERR_TIMEOUT; ++attempt) {
      written = this->uac2_ != nullptr
                    ? uac2_host_device_write(this->uac2_, this->output_, bytes, WRITE_TIMEOUT_MS)
                    : uac_host_device_write(this->uac1_, this->output_, bytes, WRITE_TIMEOUT_MS);
    }
    if (written != ESP_OK)
      break;  // Backpressure => Puffer voll genug.
    this->diag_silence_fill_frames_.fetch_add(chunk_frames);
  }
}

bool AutoUSBSpeaker::close_() {
  this->available_ = false;
  this->stop();
  this->resampler_.reset();
  const esp_err_t err = this->uac2_ != nullptr ? uac2_host_device_close(this->uac2_)
                                              : uac_host_device_close(this->uac1_);
  if (err != ESP_OK && err != ESP_ERR_INVALID_ARG) {
    ESP_LOGW(TAG, "USB audio addr=%u close failed: %s", this->device_.address, esp_err_to_name(err));
    return false;
  }
  this->uac1_ = nullptr;
  this->uac2_ = nullptr;
  ESP_LOGD(TAG, "USB audio addr=%u closed", this->device_.address);
  return true;
}

size_t AutoUSBSpeaker::play(const uint8_t *data, size_t length, TickType_t ticks_to_wait) {
  // FIX 2026-12-29 ("Knacken/Aussetzer unter Browser-Last"):
  // input_lock_ wurde mit take(..., 0) NON-BLOCKING geholt. Hält der
  // Priority-6-Worker (usb_audio_play) das Mutex, verschwand der Frame
  // still (return 0, OHNE Zaehler!). Fan-out nutzt accepted_max => das
  // HTTP-Kind nimmt an => die Quelle sieht "ok", waehrend die USB-Karte
  // Frames verliert (Live-Messung 2026-12-29: Supply-Defizit 25-37 %
  // unter Viewer-Last, waehrend der Browser einwandfrei empfieng).
  // Jetzt: begrenztes Warten. Der kritische Abschnitt ist nur ein
  // Ring-Memcpy (Mikrosekunden); 50 ms Obergrenze ist sicher. Der Aufrufer
  // uebergibt 5 Ticks — wir heben auf >=50 ms an, senken nie.
  TickType_t lock_wait = ticks_to_wait;
  if (lock_wait < pdMS_TO_TICKS(50)) lock_wait = pdMS_TO_TICKS(50);
  if (!this->available_ || this->paused_ || this->get_audio_stream_info() != audio::AudioStreamInfo(16, 2, SOURCE_RATE) ||
      xSemaphoreTake(this->input_lock_, lock_wait) != pdTRUE)
    return 0;

  size_t written = 0;
  if (length != 0 && this->available_ && !this->paused_) {
    const size_t requested = length;  // DIAG: Original-Anfrage der Quelle zaehlen.
    this->diag_play_requested_.fetch_add(requested);
    length = std::min(length, this->input_->free());
    length -= length % SOURCE_FRAME_BYTES;
    if (length != 0)
      written = this->input_->write_without_replacement(data, length, 0, false);
    // DIAG: verworfene Bytes = Klick-Indikator (Ring lueeft ueber => Takt-Drift).
    this->diag_play_dropped_.fetch_add(requested - written);
    if (written != 0) {
      this->state_ = speaker::STATE_RUNNING;
      this->last_data_ms_.store(millis());  // KLICK-FIX: Aktivitäts-Zeitstempel (Stille-Füllung).
    }
  }
  xSemaphoreGive(this->input_lock_);
  if (written != 0)
    xTaskNotifyGive(this->worker_task_.get_handle());
  return written;
}

void AutoUSBSpeaker::clear_input_() {
  if (this->input_lock_ == nullptr || this->input_ == nullptr)
    return;
  xSemaphoreTake(this->input_lock_, portMAX_DELAY);
  ++this->generation_;
  this->input_->reset();
  this->written_at_ms_ = 0;
  this->reported_frames_ = 0;
  this->state_ = speaker::STATE_STOPPED;
  xSemaphoreGive(this->input_lock_);
}

void AutoUSBSpeaker::stop() {
  this->clear_input_();
  if (this->worker_task_.get_handle() != nullptr)
    xTaskNotifyGive(this->worker_task_.get_handle());
}

bool AutoUSBSpeaker::has_unplayed_audio() const {
  const uint32_t last = this->written_at_ms_;
  return this->available_ && (this->processing_ || this->input_->available() != 0 ||
                               (last != 0 && millis() - last < PLAYOUT_MS));
}

bool AutoUSBSpeaker::has_buffered_data() const { return this->has_unplayed_audio(); }

void AutoUSBSpeaker::set_volume(float volume) {
  this->gain_ = volume > 0.0f ? static_cast<uint16_t>(std::min(volume, 1.0f) * 32768.0f) : 0;
}

const char *AutoUSBSpeaker::connection_status() const {
  if (this->is_failed())
    return "host_error";
  if (this->available_)
    return "ready";
  if (this->negotiating_)
    return "negotiating";
  return this->incompatible_ ? "unsupported" : "waiting";
}

}  // namespace esphome::usb_audio_auto
