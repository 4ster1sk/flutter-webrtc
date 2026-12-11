#ifndef FLUTTER_WEBRTC_MINIAUDIO_RNNOISE_CAPTURER_H_
#define FLUTTER_WEBRTC_MINIAUDIO_RNNOISE_CAPTURER_H_

#if defined(HAVE_MV_RNNOISE)

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

#include "mv_rnnoise.h"
#include "rnnoise_mic_capturer.h"

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#elif defined(_MSC_VER)
#pragma warning(push, 0)
#endif
#define MA_NO_DECODING
#define MA_NO_ENCODING
#define MA_NO_GENERATION
#define MA_NO_ENGINE
#define MA_NO_NODE_GRAPH
#define MA_NO_RESOURCE_MANAGER
#include "miniaudio.h"
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#elif defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace flutter_webrtc_plugin {

/// miniaudio を使った RNNoise ＋ 入力ゲイン付きマイクキャプチャ。
/// Linux（PulseAudio / PipeWire-Pulse / ALSA / JACK）および Windows（WASAPI）で
/// 48kHz / mono / 480 samples（10ms）へ変換し、nnnoiseless と
/// 入力ゲイン（-24〜+24 dB ＋ソフトリミッター）を適用して
/// RTCAudioSource::CaptureFrame へ投入する。
class MiniaudioRnnoiseCapturer final : public RnnoiseMicCapturer {
 public:
  MiniaudioRnnoiseCapturer(std::string device_id, bool enable_rnnoise,
                           double gain_db);
  ~MiniaudioRnnoiseCapturer() override;

  MiniaudioRnnoiseCapturer(const MiniaudioRnnoiseCapturer&) = delete;
  MiniaudioRnnoiseCapturer& operator=(const MiniaudioRnnoiseCapturer&) = delete;

  bool Start(scoped_refptr<RTCAudioSource> source) override;
  void Stop() override;
  void SetGainDb(double gain_db) override;

 private:
  static void DataCallback(ma_device* device, void* output, const void* input,
                           ma_uint32 frame_count);
  void OnAudioFrames(const int16_t* samples, size_t count);
  void ProcessAndEmitFrame(int16_t* pcm, float gain, bool apply_gain);
  static float GainDbToLinear(double gain_db);

  std::string device_id_;
  bool enable_rnnoise_;
  std::atomic<float> gain_linear_;
  scoped_refptr<RTCAudioSource> source_;
  MvRnnoiseState* rnnoise_ = nullptr;

  ma_context context_{};
  bool context_initialized_ = false;
  ma_device device_{};
  bool device_initialized_ = false;

  std::atomic<bool> running_{false};
  // 480 サンプル未満の端数のみ保持する固定長バッファ（コールバック内ゼロアロケーション）。
  std::array<int16_t, MV_RNNOISE_FRAME_SIZE> tail_{};
  size_t tail_len_ = 0;
  std::array<int16_t, MV_RNNOISE_FRAME_SIZE> frame_{};
};

}  // namespace flutter_webrtc_plugin

#endif  // HAVE_MV_RNNOISE

#endif  // FLUTTER_WEBRTC_MINIAUDIO_RNNOISE_CAPTURER_H_
