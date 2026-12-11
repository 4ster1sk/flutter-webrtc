#ifndef FLUTTER_WEBRTC_LINUX_PULSE_RNNOISE_CAPTURER_H_
#define FLUTTER_WEBRTC_LINUX_PULSE_RNNOISE_CAPTURER_H_

#if defined(__linux__) && defined(HAVE_LIBPULSE) && defined(HAVE_MV_RNNOISE)

#include <pulse/simple.h>

#include <atomic>
#include <string>
#include <thread>

#include "mv_rnnoise.h"
#include "rnnoise_mic_capturer.h"

namespace flutter_webrtc_plugin {

/// Linux（PulseAudio / PipeWire-Pulse）向け RNNoise ＋ 入力ゲイン付きマイクキャプチャ。
/// 48kHz / mono / 480 samples（10ms）を読み取り、任意で nnnoiseless と
/// 入力ゲイン（-24〜+24 dB ＋ソフトリミッター）を適用して CaptureFrame へ直結する。
class PulseRnnoiseCapturer final : public RnnoiseMicCapturer {
 public:
  PulseRnnoiseCapturer(std::string device_id, bool enable_rnnoise,
                       double gain_db);
  ~PulseRnnoiseCapturer() override;

  PulseRnnoiseCapturer(const PulseRnnoiseCapturer&) = delete;
  PulseRnnoiseCapturer& operator=(const PulseRnnoiseCapturer&) = delete;

  bool Start(scoped_refptr<RTCAudioSource> source) override;
  void Stop() override;
  void SetGainDb(double gain_db) override;

 private:
  void CaptureThread();
  static std::string ResolveSourceName(const std::string& device_id);
  static float GainDbToLinear(double gain_db);

  std::string device_id_;
  bool enable_rnnoise_;
  std::atomic<float> gain_linear_;
  scoped_refptr<RTCAudioSource> source_;
  pa_simple* simple_ = nullptr;
  MvRnnoiseState* rnnoise_ = nullptr;
  std::atomic<bool> running_{false};
  std::thread capture_thread_;
};

}  // namespace flutter_webrtc_plugin

#endif  // __linux__ && HAVE_LIBPULSE && HAVE_MV_RNNOISE

#endif  // FLUTTER_WEBRTC_LINUX_PULSE_RNNOISE_CAPTURER_H_
