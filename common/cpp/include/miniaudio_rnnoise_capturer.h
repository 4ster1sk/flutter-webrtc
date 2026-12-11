#ifndef FLUTTER_WEBRTC_MINIAUDIO_RNNOISE_CAPTURER_H_
#define FLUTTER_WEBRTC_MINIAUDIO_RNNOISE_CAPTURER_H_

#if defined(HAVE_MV_RNNOISE)

#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "mv_rnnoise.h"
#include "rnnoise_mic_capturer.h"

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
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
#endif

namespace flutter_webrtc_plugin {

/// miniaudio を使った RNNoise ＋ 入力ゲイン付きマイクキャプチャ。
/// Linux（PulseAudio / PipeWire-Pulse / ALSA / JACK）をはじめ、OS の
/// オーディオバックエンドを自動選択して 48kHz / mono / 480 samples（10ms）へ
/// 変換し、nnnoiseless と入力ゲイン（-24〜+24 dB ＋ソフトリミッター）を適用して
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
  std::vector<int16_t> pending_;
  std::array<int16_t, MV_RNNOISE_FRAME_SIZE> frame_{};
};

}  // namespace flutter_webrtc_plugin

#endif  // HAVE_MV_RNNOISE

#endif  // FLUTTER_WEBRTC_MINIAUDIO_RNNOISE_CAPTURER_H_
