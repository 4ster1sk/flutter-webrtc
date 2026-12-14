#ifndef FLUTTER_WEBRTC_REMOTE_AUDIO_RNNOISE_ENGINE_H_
#define FLUTTER_WEBRTC_REMOTE_AUDIO_RNNOISE_ENGINE_H_

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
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

  // リモート RNNoise 再生ジッターバッファの目標長（ms）。20〜200 に clamp し、
  // 現在再生中の全トラックへ即時反映する。デバッグ用途。
  void SetJitterBufferMs(int ms);
  int jitter_buffer_ms() const;

 private:
#if defined(HAVE_MV_RNNOISE)
  class TrackSink;

  static void DataCallback(ma_device* device, void* output, const void* input,
                           ma_uint32 frame_count);
  void RenderMix(int16_t* output, ma_uint32 frame_count);
  bool EnsurePlaybackStartedLocked();
  void StopPlaybackLocked();
  void RebuildActiveSinksLocked();

  // 5 秒ごとに各トラックの統計を stderr へ出す診断スレッド。
  // コンストラクタで開始し Shutdown() で停止する。
  void DiagnosticsLoop();
  void StopDiagnostics();
  // interval_s は前回ログからの経過秒数（毎秒レートの換算に使う）。
  void LogTrackStats(double interval_s);

  // RNNoise 推論を WebRTC の Playout スレッド（OnData）から切り離すための
  // 専用ワーカースレッド。コンストラクタで開始し Shutdown() で停止する。
  void RnnoiseWorkerLoop();
  void StopRnnoiseWorker();
  void NotifyRnnoiseWorker();

  // Protects tracks_ and device lifecycle (never held while calling
  // RTCAudioTrack::RemoveSink).
  std::mutex mutex_;
  // Protects active_sinks_ read by the audio callback.
  std::mutex callback_mutex_;
  // Protects worker_sinks_ read by the RNNoise worker thread.
  std::mutex worker_sinks_mutex_;

  // 診断スレッドの待機・停止用（mutex_ とは独立に扱う）。
  std::mutex diagnostics_mutex_;
  std::condition_variable diagnostics_cv_;
  std::thread diagnostics_thread_;
  bool diagnostics_stop_ = false;
  std::atomic<bool> diagnostics_running_{false};

  // RNNoise ワーカースレッドの待機・停止用（mutex_ とは独立に扱う）。
  std::mutex worker_mutex_;
  std::condition_variable worker_cv_;
  std::thread worker_thread_;
  bool worker_stop_ = false;
  std::atomic<bool> worker_running_{false};
  std::atomic<bool> worker_has_work_{false};

  std::unordered_map<std::string, std::shared_ptr<TrackSink>> tracks_;
  std::vector<std::shared_ptr<TrackSink>> active_sinks_;
  std::vector<std::shared_ptr<TrackSink>> worker_sinks_;
  std::vector<float> mix_scratch_;

  std::string output_device_id_;
  ma_context context_{};
  ma_device device_{};
  bool context_initialized_ = false;
  bool device_initialized_ = false;
  bool device_started_ = false;
#endif

  // 目標バッファ長（ms）。RNNoise 非対応ビルドでも設定値は保持する。
  std::atomic<int> jitter_buffer_ms_{40};
};

}  // namespace flutter_webrtc_plugin

#endif  // FLUTTER_WEBRTC_REMOTE_AUDIO_RNNOISE_ENGINE_H_
