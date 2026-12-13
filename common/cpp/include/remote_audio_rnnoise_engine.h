#ifndef FLUTTER_WEBRTC_REMOTE_AUDIO_RNNOISE_ENGINE_H_
#define FLUTTER_WEBRTC_REMOTE_AUDIO_RNNOISE_ENGINE_H_

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "rtc_audio_track.h"

#if defined(HAVE_MV_RNNOISE)
#include "miniaudio.h"
#include "mv_rnnoise.h"
#endif

namespace flutter_webrtc_plugin {

// Per-remote-audio-track RNNoise denoiser with a single shared miniaudio
// playback device. When enabled on a track, raw PCM is tapped via
// RTCAudioTrack::AddSink (which runs before WebRTC's output volume scaling),
// WebRTC's own mix output for that track is silenced via SetVolume(0.0), and
// the denoised + user-volume-scaled PCM is mixed into the shared playback
// device.
class RemoteAudioRnnoiseEngine {
 public:
  RemoteAudioRnnoiseEngine();
  ~RemoteAudioRnnoiseEngine();

  RemoteAudioRnnoiseEngine(const RemoteAudioRnnoiseEngine&) = delete;
  RemoteAudioRnnoiseEngine& operator=(const RemoteAudioRnnoiseEngine&) = delete;

  bool IsAvailable() const;

  // Enables or disables RNNoise for a remote audio track.
  // Returns true if the request was handled (true on disable even if track was
  // not active; false on enable when RNNoise is unavailable or startup fails).
  bool SetTrackNoiseSuppression(
      const std::string& track_id,
      libwebrtc::scoped_refptr<libwebrtc::RTCAudioTrack> track,
      bool enabled,
      double volume);

  // If `track_id` is currently managed by this engine, updates its playback
  // gain and returns true (caller should NOT forward SetVolume to WebRTC so
  // the WebRTC mix stays silenced). Returns false if not managed.
  bool UpdateTrackVolume(const std::string& track_id, double volume);

  // Mirrors MediaStreamTrack.enabled for managed tracks (e.g. deafen).
  void SetTrackMuted(const std::string& track_id, bool muted);

  // Follows selectAudioOutput(deviceId) on desktop.
  void SetOutputDevice(const std::string& device_id);

  // Detaches sink and releases state when a remote track is removed/disposed.
  void RemoveTrack(const std::string& track_id);

  // Stops playback and detaches all sinks on plugin teardown.
  void Shutdown();

 private:
#if defined(HAVE_MV_RNNOISE)
  class TrackSink;

  static void DataCallback(ma_device* device, void* output, const void* input,
                           ma_uint32 frame_count);
  void RenderMix(int16_t* output, ma_uint32 frame_count);
  bool EnsurePlaybackStartedLocked();
  void StopPlaybackLocked();
  void RebuildActiveSinksLocked();

  // Protects tracks_ and device lifecycle (never held while calling
  // RTCAudioTrack::RemoveSink).
  std::mutex mutex_;
  // Protects active_sinks_ read by the audio callback.
  std::mutex callback_mutex_;

  std::unordered_map<std::string, std::shared_ptr<TrackSink>> tracks_;
  std::vector<std::shared_ptr<TrackSink>> active_sinks_;
  std::vector<float> mix_scratch_;

  std::string output_device_id_;
  ma_context context_{};
  ma_device device_{};
  bool context_initialized_ = false;
  bool device_initialized_ = false;
  bool device_started_ = false;
#endif
};

}  // namespace flutter_webrtc_plugin

#endif  // FLUTTER_WEBRTC_REMOTE_AUDIO_RNNOISE_ENGINE_H_
