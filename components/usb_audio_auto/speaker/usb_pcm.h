#pragma once

#include <cstddef>
#include <cstdint>

namespace esphome::usb_audio_auto {

inline constexpr uint32_t SOURCE_RATE = 44100;
inline constexpr size_t SOURCE_FRAME_BYTES = 2 * sizeof(int16_t);
inline constexpr uint16_t MAX_PACKET_BYTES = 600;
// Diagnose/Filter fuer die vom GERAET gemeldete Endpunkt-Maxpacketgroesse.
// Full-Speed erlaubt bis 1024 Bytes; der alte harte Wert 600 koennte
// komplette Playback-Interfaces aussortieren (verdacht bei Mischpult).
inline constexpr uint16_t DEVICE_EP_MAX_PACKET_BYTES = 1024;
inline constexpr uint32_t PREFERRED_RATES[] = {SOURCE_RATE, 48000, 32000, 96000, 88200, 24000,
                                               22050, 16000, 11025, 8000, 192000, 176400};

struct Format {
  uint32_t rate;
  uint8_t channels;
  uint8_t bits;
  uint8_t slot_bytes;

  size_t frame_bytes() const { return channels * slot_bytes; }

  bool fits() const {
    return rate >= 8000 && rate <= 192000 && channels != 0 && bits >= 16 &&
           slot_bytes >= 2 && slot_bytes <= 4 && bits <= slot_bytes * 8 &&
           ((rate + 999) / 1000) * frame_bytes() <= MAX_PACKET_BYTES;
  }

  bool same_request(const Format &other) const {
    return rate == other.rate && channels == other.channels && bits == other.bits;
  }
};

inline bool supports_rate(uint32_t rate, uint32_t low, uint32_t high, uint32_t step) {
  return rate >= low && rate <= high && (step == 0 || (rate - low) % step == 0);
}

inline unsigned format_rank(const Format &format) {
  unsigned rate_rank = sizeof(PREFERRED_RATES) / sizeof(*PREFERRED_RATES);
  for (unsigned index = 0; index < rate_rank; ++index) {
    if (PREFERRED_RATES[index] == format.rate) {
      rate_rank = index;
      break;
    }
  }
  const unsigned channels_rank = format.channels == 2 ? 0 : format.channels == 1 ? 2 : 1;
  return channels_rank * 256 + rate_rank * 8 + format.slot_bytes;
}

// USB PCM is little-endian and left-justified in the sample slot. For a mono
// endpoint mix L/R; for more than two channels send L/R on the first pair.
inline void pack_pcm(const int16_t *stereo, size_t frames, const Format &format, uint16_t gain, uint8_t *output) {
  for (size_t frame = 0; frame < frames; ++frame) {
    const int32_t left = *stereo++;
    const int32_t right = *stereo++;
    for (unsigned channel = 0; channel < format.channels; ++channel) {
      int32_t sample = 0;
      if (format.channels == 1)
        sample = (left + right) / 2;
      else if (channel < 2)
        sample = channel == 0 ? left : right;
      sample = sample * gain / 32768;
      const uint32_t slot = static_cast<uint32_t>(sample) << (8 * (format.slot_bytes - 2));
      for (unsigned byte = 0; byte < format.slot_bytes; ++byte)
        *output++ = static_cast<uint8_t>(slot >> (8 * byte));
    }
  }
}

}  // namespace esphome::usb_audio_auto
