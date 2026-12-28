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
  std::unique_ptr<esp_audio_libs::resampler::Resampler> resampler_;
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

  int16_t input_samples_[INPUT_FRAMES * 2]{};
  int16_t resampled_[RESAMPLED_FRAMES * 2]{};
  uint8_t output_[WRITE_BUFFER_BYTES]{};
  uint32_t resampler_generation_{0};
};

}  // namespace esphome::usb_audio_auto
