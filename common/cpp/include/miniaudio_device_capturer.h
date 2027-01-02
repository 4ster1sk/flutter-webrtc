#ifndef FLUTTER_WEBRTC_MINIAUDIO_DEVICE_CAPTURER_H_
#define FLUTTER_WEBRTC_MINIAUDIO_DEVICE_CAPTURER_H_

#include <memory>
#include <string>

#include "rtc_audio_source.h"

namespace flutter_webrtc_plugin {

using libwebrtc::RTCAudioSource;
using libwebrtc::scoped_refptr;

/// 任意のオーディオ入力デバイスから 48kHz / 10ms PCM を取得し、
/// DSP（AEC / NS / AGC / HighPass）無しで RTCAudioSource::CaptureFrame へ
/// 投入するキャプチャの共通インターフェース。
class CustomAudioDeviceCapturer {
 public:
  virtual ~CustomAudioDeviceCapturer() = default;

  virtual bool Start(scoped_refptr<RTCAudioSource> source) = 0;
  virtual void Stop() = 0;
};

#if defined(HAVE_MV_RNNOISE)
std::unique_ptr<CustomAudioDeviceCapturer> CreateCustomAudioDeviceCapturer(
    const std::string& device_id, int channels);
#else
inline std::unique_ptr<CustomAudioDeviceCapturer>
CreateCustomAudioDeviceCapturer(const std::string&, int) {
  return nullptr;
}
#endif

}  // namespace flutter_webrtc_plugin

#endif  // FLUTTER_WEBRTC_MINIAUDIO_DEVICE_CAPTURER_H_
