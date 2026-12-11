#ifndef FLUTTER_WEBRTC_RNNOISE_MIC_CAPTURER_H_
#define FLUTTER_WEBRTC_RNNOISE_MIC_CAPTURER_H_

#include <memory>
#include <string>

#include "rtc_audio_source.h"

namespace flutter_webrtc_plugin {

using libwebrtc::RTCAudioSource;
using libwebrtc::scoped_refptr;

/// マイクから 48kHz / 10ms PCM を取得し、任意で RNNoise と入力ゲイン（＋ソフトリミッター）
/// を適用して RTCAudioSource::CaptureFrame に投入するキャプチャの共通インターフェース。
class RnnoiseMicCapturer {
 public:
  virtual ~RnnoiseMicCapturer() = default;

  virtual bool Start(scoped_refptr<RTCAudioSource> source) = 0;
  virtual void Stop() = 0;
  virtual void SetGainDb(double gain_db) = 0;
};

#if defined(__linux__) && defined(HAVE_LIBPULSE) && defined(HAVE_MV_RNNOISE)
std::unique_ptr<RnnoiseMicCapturer> CreateRnnoiseMicCapturer(
    const std::string& device_id, bool enable_rnnoise, double gain_db);
#else
inline std::unique_ptr<RnnoiseMicCapturer> CreateRnnoiseMicCapturer(
    const std::string&, bool, double) {
  return nullptr;
}
#endif

}  // namespace flutter_webrtc_plugin

#endif  // FLUTTER_WEBRTC_RNNOISE_MIC_CAPTURER_H_
