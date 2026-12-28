#include "../components/usb_audio_auto/speaker/usb_pcm.h"

#include <array>
#include <cassert>

using namespace esphome::usb_audio_auto;

int main() {
  const Format stereo_441{44100, 2, 16, 2};
  const Format stereo_48{48000, 2, 24, 4};
  const Format mono_441{44100, 1, 16, 2};
  const Format multi_48{48000, 4, 24, 3};
  assert(stereo_441.fits() && stereo_48.fits() && mono_441.fits() && multi_48.fits());
  assert(format_rank(stereo_441) < format_rank(stereo_48));
  assert(format_rank(stereo_48) < format_rank(multi_48));
  assert(format_rank(multi_48) < format_rank(mono_441));
  assert((!Format{96000, 2, 32, 4}.fits()));
  assert((!Format{48000, 2, 24, 2}.fits()));
  assert(!supports_rate(44100, 48000, 48000, 0));
  assert(supports_rate(48000, 48000, 48000, 0));
  assert(!supports_rate(44100, 32000, 48000, 16000));

  const int16_t input[]{0x1234, -0x4321};
  std::array<uint8_t, 4> stereo{};
  pack_pcm(input, 1, stereo_441, 32768, stereo.data());
  assert((stereo == std::array<uint8_t, 4>{0x34, 0x12, 0xdf, 0xbc}));

  std::array<uint8_t, 8> padded{};
  pack_pcm(input, 1, stereo_48, 32768, padded.data());
  assert((padded == std::array<uint8_t, 8>{0, 0, 0x34, 0x12, 0, 0, 0xdf, 0xbc}));

  std::array<uint8_t, 12> multi{};
  pack_pcm(input, 1, multi_48, 32768, multi.data());
  assert((multi == std::array<uint8_t, 12>{0, 0x34, 0x12, 0, 0xdf, 0xbc, 0, 0, 0, 0, 0, 0}));

  const int16_t cancel[]{32767, -32767};
  std::array<uint8_t, 2> mono{};
  pack_pcm(cancel, 1, mono_441, 32768, mono.data());
  assert((mono == std::array<uint8_t, 2>{0, 0}));
  pack_pcm(input, 1, stereo_441, 0, stereo.data());
  assert((stereo == std::array<uint8_t, 4>{0, 0, 0, 0}));
}
