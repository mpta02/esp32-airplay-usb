#include "usb_audio_auto.h"

#include "esphome/core/hal.h"
#include "esphome/core/log.h"

#include <algorithm>
#include <array>
#include <esp_timer.h>
#include <usb/usb_host.h>
#include <vector>

namespace esphome::usb_audio_auto {

static const char *const TAG = "usb_audio_auto";
static constexpr uint32_t DRIVER_BUFFER_BYTES = 8192;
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
  this->input_ = ring_buffer::RingBuffer::create(12288);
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
  if (event == UAC_HOST_DRIVER_EVENT_DISCONNECTED)
    static_cast<AutoUSBSpeaker *>(arg)->signal_lost_();
}

void AutoUSBSpeaker::device_event_2_(uac2_host_device_handle_t, uac2_host_device_event_t event, void *arg) {
  auto *self = static_cast<AutoUSBSpeaker *>(arg);
  if (event == UAC2_HOST_DEVICE_EVENT_DISCONNECTED)
    self->signal_lost_();
  else if (event == UAC2_HOST_DEVICE_EVENT_STREAM_ERROR)
    self->signal_lost_(true);
}

void AutoUSBSpeaker::signal_lost_(bool retry) {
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
        .buffer_threshold = 0, .callback = &AutoUSBSpeaker::device_event_2_, .callback_arg = this,
    };
    result = uac2_host_device_open(&config, &this->uac2_);
    if (result == ESP_OK)
      selected = this->select_uac2_format_(device.interface);
  } else {
    const uac_host_device_config_t config = {
        .addr = device.address, .iface_num = device.interface, .buffer_size = DRIVER_BUFFER_BYTES,
        .buffer_threshold = 0, .callback = &AutoUSBSpeaker::device_event_, .callback_arg = this,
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
  if (this->format_.rate == SOURCE_RATE)
    return true;

  namespace sinc = esp_audio_libs::resampler;
  this->resampler_ = std::make_unique<sinc::Resampler>(INPUT_FRAMES * 2, RESAMPLED_FRAMES * 2);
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
  if (this->resampler_->initialize(config))
    return true;
  this->resampler_.reset();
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
  const size_t frames = this->input_->read(this->input_samples_, sizeof(this->input_samples_)) / SOURCE_FRAME_BYTES;
  this->processing_ = frames != 0;
  xSemaphoreGive(this->input_lock_);

  if (frames == 0) {
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
    return;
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
    }
    if (written == ESP_OK && generation == this->generation_) {
      this->written_at_ms_ = millis();
      this->reported_frames_.fetch_add(consumed);
    } else if (written != ESP_OK && generation == this->generation_ && this->available_ && !this->paused_) {
      ESP_LOGW(TAG, "USB audio write failed: %s", esp_err_to_name(written));
      this->signal_lost_(true);
    }
  }
  this->processing_ = false;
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

size_t AutoUSBSpeaker::play(const uint8_t *data, size_t length, TickType_t) {
  if (!this->available_ || this->paused_ || this->get_audio_stream_info() != audio::AudioStreamInfo(16, 2, SOURCE_RATE) ||
      xSemaphoreTake(this->input_lock_, 0) != pdTRUE)
    return 0;

  size_t written = 0;
  if (length != 0 && this->available_ && !this->paused_) {
    length = std::min(length, this->input_->free());
    length -= length % SOURCE_FRAME_BYTES;
    if (length != 0)
      written = this->input_->write_without_replacement(data, length, 0, false);
    if (written != 0)
      this->state_ = speaker::STATE_RUNNING;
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
