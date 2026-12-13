#include "remote_audio_rnnoise_engine.h"

#if defined(HAVE_MV_RNNOISE)

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace flutter_webrtc_plugin {

namespace {

constexpr int kSampleRate = MV_RNNOISE_SAMPLE_RATE;        // 48000
constexpr size_t kFrameSize = MV_RNNOISE_FRAME_SIZE;       // 480 (10ms)
constexpr size_t kRingCapacity = 4096;                     // ~85ms @ 48kHz (power of 2)
constexpr size_t kRingMask = kRingCapacity - 1;
constexpr size_t kPrerollSamples = kFrameSize * 2;         // 20ms initial preroll
constexpr size_t kMaxBufferedSamples = kFrameSize * 6;     // 60ms cap to avoid latency drift
constexpr float kLimiterKnee = 0.95f;
constexpr float kMaxVolume = 2.0f;

inline float ApplySoftLimiter(float v) {
  const float abs_v = std::fabs(v);
  if (abs_v <= kLimiterKnee) return v;
  const float headroom = 1.0f - kLimiterKnee;
  const float compressed =
      kLimiterKnee + headroom * std::tanh((abs_v - kLimiterKnee) / headroom);
  return v >= 0.0f ? compressed : -compressed;
}

inline float ClampVolume(double v) {
  if (std::isnan(v) || v < 0.0) return 0.0f;
  if (v > static_cast<double>(kMaxVolume)) return kMaxVolume;
  return static_cast<float>(v);
}

std::string NativePlaybackDeviceIdString(ma_backend backend,
                                         const ma_device_id& id) {
#if defined(__linux__)
  if (backend == ma_backend_pulseaudio) {
    return std::string(id.pulse);
  }
  if (backend == ma_backend_alsa) {
    return std::string(id.alsa);
  }
#elif defined(_WIN32)
  if (backend == ma_backend_wasapi) {
    const wchar_t* wide = id.wasapi;
    if (wide == nullptr || wide[0] == L'\0') return std::string();
    const int needed =
        WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) return std::string();
    std::string out(static_cast<size_t>(needed - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide, -1, &out[0], needed, nullptr,
                        nullptr);
    return out;
  }
#else
  (void)backend;
  (void)id;
#endif
  return std::string();
}

}  // namespace

class RemoteAudioRnnoiseEngine::TrackSink : public libwebrtc::AudioTrackSink {
 public:
  TrackSink(libwebrtc::scoped_refptr<libwebrtc::RTCAudioTrack> track,
            MvRnnoiseState* rnnoise,
            double initial_volume)
      : track_(std::move(track)),
        rnnoise_(rnnoise),
        volume_(ClampVolume(initial_volume)),
        muted_(track_ ? !track_->enabled() : false) {}

  ~TrackSink() override {
    if (rnnoise_) {
      mv_rnnoise_destroy(rnnoise_);
      rnnoise_ = nullptr;
    }
  }

  libwebrtc::scoped_refptr<libwebrtc::RTCAudioTrack> track() const {
    return track_;
  }

  void SetVolume(double volume) {
    volume_.store(ClampVolume(volume), std::memory_order_relaxed);
  }

  float volume() const { return volume_.load(std::memory_order_relaxed); }

  void SetMuted(bool muted) {
    muted_.store(muted, std::memory_order_relaxed);
    if (muted) {
      flush_requested_.store(true, std::memory_order_release);
    }
  }

  void Deactivate() { active_.store(false, std::memory_order_release); }

  void OnData(const void* audio_data,
              int bits_per_sample,
              int sample_rate,
              size_t number_of_channels,
              size_t number_of_frames) override {
    if (!active_.load(std::memory_order_acquire)) return;
    if (!audio_data || bits_per_sample != 16 || sample_rate <= 0 ||
        number_of_channels == 0 || number_of_frames == 0) {
      return;
    }

    const auto* pcm = static_cast<const int16_t*>(audio_data);
    if (muted_.load(std::memory_order_relaxed)) {
      accum_len_ = 0;
      return;
    }

    // Downmix to mono into scratch buffer.
    mono_scratch_.resize(number_of_frames);
    if (number_of_channels == 1) {
      std::memcpy(mono_scratch_.data(), pcm,
                  number_of_frames * sizeof(int16_t));
    } else {
      for (size_t i = 0; i < number_of_frames; ++i) {
        int32_t sum = 0;
        for (size_t ch = 0; ch < number_of_channels; ++ch) {
          sum += pcm[i * number_of_channels + ch];
        }
        mono_scratch_[i] =
            static_cast<int16_t>(sum / static_cast<int32_t>(number_of_channels));
      }
    }

    if (sample_rate == kSampleRate) {
      last_sample_rate_ = kSampleRate;
      PushMono48k(mono_scratch_.data(), mono_scratch_.size());
      return;
    }

    // Linear interpolation resampler to 48kHz.
    if (last_sample_rate_ != sample_rate) {
      last_sample_rate_ = sample_rate;
      resample_pos_ = 0.0;
      prev_sample_ = mono_scratch_[0];
    }
    const double step = static_cast<double>(sample_rate) /
                        static_cast<double>(kSampleRate);
    resample_scratch_.clear();
    const double in_len = static_cast<double>(mono_scratch_.size());
    while (resample_pos_ < in_len) {
      const int idx = static_cast<int>(std::floor(resample_pos_));
      const double frac = resample_pos_ - static_cast<double>(idx);
      const float s0 = (idx <= 0)
                           ? static_cast<float>(prev_sample_)
                           : static_cast<float>(mono_scratch_[idx - 1]);
      const float s1 = static_cast<float>(mono_scratch_[idx]);
      const float interp = s0 + static_cast<float>(frac) * (s1 - s0);
      const float clamped =
          (std::max)(-32768.0f, (std::min)(32767.0f, interp));
      resample_scratch_.push_back(static_cast<int16_t>(std::lrintf(clamped)));
      resample_pos_ += step;
    }
    resample_pos_ -= in_len;
    prev_sample_ = mono_scratch_.back();

    if (!resample_scratch_.empty()) {
      PushMono48k(resample_scratch_.data(), resample_scratch_.size());
    }
  }

  // Called only from the miniaudio playback callback thread.
  void MixInto(float* mix_buf, size_t frame_count) {
    if (!active_.load(std::memory_order_acquire)) return;

    if (flush_requested_.exchange(false, std::memory_order_acq_rel)) {
      const size_t w = write_idx_.load(std::memory_order_acquire);
      read_idx_.store(w, std::memory_order_release);
      primed_ = false;
    }

    if (muted_.load(std::memory_order_relaxed)) {
      const size_t w = write_idx_.load(std::memory_order_acquire);
      read_idx_.store(w, std::memory_order_release);
      primed_ = false;
      return;
    }

    size_t r = read_idx_.load(std::memory_order_relaxed);
    const size_t w = write_idx_.load(std::memory_order_acquire);
    size_t avail = w - r;

    if (!primed_) {
      if (avail < kPrerollSamples) return;
      primed_ = true;
    }

    // Drop oldest samples if buffer grew beyond latency cap.
    if (avail > kMaxBufferedSamples) {
      const size_t drop = avail - kPrerollSamples;
      r += drop;
      avail -= drop;
    }

    const size_t to_read = (std::min)(frame_count, avail);
    if (to_read == 0) {
      primed_ = false;
      return;
    }

    const float gain = volume_.load(std::memory_order_relaxed);
    if (gain > 0.0001f) {
      const float scale = gain / 32768.0f;
      for (size_t i = 0; i < to_read; ++i) {
        mix_buf[i] += static_cast<float>(ring_[(r + i) & kRingMask]) * scale;
      }
    }
    read_idx_.store(r + to_read, std::memory_order_release);
    if (to_read < frame_count) {
      primed_ = false;
    }
  }

 private:
  void PushMono48k(const int16_t* samples, size_t count) {
    size_t offset = 0;
    while (offset < count) {
      const size_t need = kFrameSize - accum_len_;
      const size_t take = (std::min)(need, count - offset);
      std::memcpy(accum_.data() + accum_len_, samples + offset,
                  take * sizeof(int16_t));
      accum_len_ += take;
      offset += take;

      if (accum_len_ == kFrameSize) {
        mv_rnnoise_process_i16(rnnoise_, accum_.data(), kFrameSize);
        WriteToRing(accum_.data(), kFrameSize);
        accum_len_ = 0;
      }
    }
  }

  void WriteToRing(const int16_t* samples, size_t count) {
    const size_t w = write_idx_.load(std::memory_order_relaxed);
    const size_t r = read_idx_.load(std::memory_order_acquire);
    const size_t used = w - r;
    const size_t free_space =
        (used < kRingCapacity) ? (kRingCapacity - used) : 0;
    if (free_space < count) {
      // Consumer fell behind; drop this frame rather than overwriting unread
      // data across threads.
      return;
    }
    for (size_t i = 0; i < count; ++i) {
      ring_[(w + i) & kRingMask] = samples[i];
    }
    write_idx_.store(w + count, std::memory_order_release);
  }

  libwebrtc::scoped_refptr<libwebrtc::RTCAudioTrack> track_;
  MvRnnoiseState* rnnoise_ = nullptr;
  std::atomic<float> volume_{1.0f};
  std::atomic<bool> muted_{false};
  std::atomic<bool> active_{true};
  std::atomic<bool> flush_requested_{false};

  // Producer-only (WebRTC audio thread) state.
  std::vector<int16_t> mono_scratch_;
  std::vector<int16_t> resample_scratch_;
  std::array<int16_t, kFrameSize> accum_{};
  size_t accum_len_ = 0;
  int last_sample_rate_ = 0;
  double resample_pos_ = 0.0;
  int16_t prev_sample_ = 0;

  // Lock-free SPSC ring buffer.
  std::array<int16_t, kRingCapacity> ring_{};
  std::atomic<size_t> read_idx_{0};
  std::atomic<size_t> write_idx_{0};
  // Consumer-only (miniaudio callback thread) state.
  bool primed_ = false;
};

RemoteAudioRnnoiseEngine::RemoteAudioRnnoiseEngine() = default;

RemoteAudioRnnoiseEngine::~RemoteAudioRnnoiseEngine() { Shutdown(); }

bool RemoteAudioRnnoiseEngine::IsAvailable() const { return true; }

void RemoteAudioRnnoiseEngine::DataCallback(ma_device* device,
                                            void* output,
                                            const void* /*input*/,
                                            ma_uint32 frame_count) {
  auto* self = static_cast<RemoteAudioRnnoiseEngine*>(device->pUserData);
  if (!self || !output || frame_count == 0) return;
  self->RenderMix(static_cast<int16_t*>(output), frame_count);
}

void RemoteAudioRnnoiseEngine::RenderMix(int16_t* output,
                                         ma_uint32 frame_count) {
  std::unique_lock<std::mutex> lock(callback_mutex_, std::try_to_lock);
  if (!lock.owns_lock() || active_sinks_.empty()) {
    std::memset(output, 0, frame_count * sizeof(int16_t));
    return;
  }

  if (mix_scratch_.size() < frame_count) {
    // Only grows once on the first larger callback if needed.
    mix_scratch_.resize(frame_count);
  }
  std::fill_n(mix_scratch_.data(), frame_count, 0.0f);

  for (const auto& sink : active_sinks_) {
    sink->MixInto(mix_scratch_.data(), frame_count);
  }

  for (ma_uint32 i = 0; i < frame_count; ++i) {
    const float limited = ApplySoftLimiter(mix_scratch_[i]);
    const float scaled = limited * 32767.0f;
    const float clamped = (std::max)(-32768.0f, (std::min)(32767.0f, scaled));
    output[i] = static_cast<int16_t>(std::lrintf(clamped));
  }
}

void RemoteAudioRnnoiseEngine::RebuildActiveSinksLocked() {
  std::vector<std::shared_ptr<TrackSink>> next;
  next.reserve(tracks_.size());
  for (const auto& kv : tracks_) {
    next.push_back(kv.second);
  }
  std::lock_guard<std::mutex> cb_lock(callback_mutex_);
  active_sinks_.swap(next);
}

bool RemoteAudioRnnoiseEngine::EnsurePlaybackStartedLocked() {
  if (device_started_) return true;

  if (!context_initialized_) {
    ma_result res = ma_context_init(nullptr, 0, nullptr, &context_);
    if (res != MA_SUCCESS) {
      std::cerr << "[RemoteAudioRnnoise] ma_context_init failed: "
                << ma_result_description(res) << "\n";
      return false;
    }
    context_initialized_ = true;
  }

  ma_device_id matched_id{};
  bool has_matched_id = false;
  if (!output_device_id_.empty() && output_device_id_ != "default") {
    ma_device_info* playback_infos = nullptr;
    ma_uint32 playback_count = 0;
    if (ma_context_get_devices(&context_, &playback_infos, &playback_count,
                               nullptr, nullptr) == MA_SUCCESS) {
      for (ma_uint32 i = 0; i < playback_count; ++i) {
        const std::string native_id =
            NativePlaybackDeviceIdString(context_.backend, playback_infos[i].id);
        const std::string name(playback_infos[i].name);
        if ((!native_id.empty() && native_id == output_device_id_) ||
            name == output_device_id_) {
          matched_id = playback_infos[i].id;
          has_matched_id = true;
          break;
        }
      }
    }
  }

  ma_device_config cfg = ma_device_config_init(ma_device_type_playback);
  cfg.playback.format = ma_format_s16;
  cfg.playback.channels = 1;
  cfg.sampleRate = kSampleRate;
  cfg.periodSizeInFrames = kFrameSize;
  cfg.dataCallback = &RemoteAudioRnnoiseEngine::DataCallback;
  cfg.pUserData = this;
  if (has_matched_id) {
    cfg.playback.pDeviceID = &matched_id;
  }

  mix_scratch_.assign(kFrameSize * 4, 0.0f);

  ma_result res = ma_device_init(&context_, &cfg, &device_);
  if (res != MA_SUCCESS && has_matched_id) {
    cfg.playback.pDeviceID = nullptr;
    res = ma_device_init(&context_, &cfg, &device_);
  }
  if (res != MA_SUCCESS) {
    std::cerr << "[RemoteAudioRnnoise] ma_device_init failed: "
              << ma_result_description(res) << "\n";
    return false;
  }
  device_initialized_ = true;

  res = ma_device_start(&device_);
  if (res != MA_SUCCESS) {
    std::cerr << "[RemoteAudioRnnoise] ma_device_start failed: "
              << ma_result_description(res) << "\n";
    ma_device_uninit(&device_);
    device_initialized_ = false;
    return false;
  }
  device_started_ = true;
  return true;
}

void RemoteAudioRnnoiseEngine::StopPlaybackLocked() {
  if (device_started_) {
    ma_device_stop(&device_);
    device_started_ = false;
  }
  if (device_initialized_) {
    ma_device_uninit(&device_);
    device_initialized_ = false;
  }
  if (context_initialized_) {
    ma_context_uninit(&context_);
    context_initialized_ = false;
  }
}

bool RemoteAudioRnnoiseEngine::SetTrackNoiseSuppression(
    const std::string& track_id,
    libwebrtc::scoped_refptr<libwebrtc::RTCAudioTrack> track,
    bool enabled,
    double volume) {
  if (!enabled) {
    std::shared_ptr<TrackSink> removed;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      auto it = tracks_.find(track_id);
      if (it != tracks_.end()) {
        removed = std::move(it->second);
        tracks_.erase(it);
        removed->Deactivate();
        RebuildActiveSinksLocked();
        if (tracks_.empty()) {
          StopPlaybackLocked();
        }
      }
    }
    if (removed && removed->track()) {
      removed->track()->RemoveSink(removed.get());
      removed->track()->SetVolume(volume >= 0.0 ? volume : removed->volume());
    } else if (track && volume >= 0.0) {
      track->SetVolume(volume);
    }
    return true;
  }

  if (!track) return false;

  std::shared_ptr<TrackSink> replaced;
  std::shared_ptr<TrackSink> created;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = tracks_.find(track_id);
    if (it != tracks_.end()) {
      if (it->second->track().get() == track.get()) {
        it->second->SetVolume(volume);
        track->SetVolume(0.0);
        return true;
      }
      replaced = std::move(it->second);
      tracks_.erase(it);
      replaced->Deactivate();
    }

    MvRnnoiseState* state = mv_rnnoise_create();
    if (!state) {
      std::cerr << "[RemoteAudioRnnoise] mv_rnnoise_create failed.\n";
      RebuildActiveSinksLocked();
      return false;
    }

    if (!EnsurePlaybackStartedLocked()) {
      mv_rnnoise_destroy(state);
      RebuildActiveSinksLocked();
      return false;
    }

    created = std::make_shared<TrackSink>(track, state, volume);
    tracks_[track_id] = created;
    RebuildActiveSinksLocked();
  }

  if (replaced && replaced->track()) {
    replaced->track()->RemoveSink(replaced.get());
  }

  // Silence WebRTC's own mix output first, then attach the sink (channel_receive
  // invokes audio_sink_->OnData before applying output_gain_).
  track->SetVolume(0.0);
  track->AddSink(created.get());
  return true;
}

bool RemoteAudioRnnoiseEngine::UpdateTrackVolume(const std::string& track_id,
                                                 double volume) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = tracks_.find(track_id);
  if (it == tracks_.end()) return false;
  it->second->SetVolume(volume);
  if (it->second->track()) {
    it->second->track()->SetVolume(0.0);
  }
  return true;
}

void RemoteAudioRnnoiseEngine::SetTrackMuted(const std::string& track_id,
                                             bool muted) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = tracks_.find(track_id);
  if (it == tracks_.end()) return;
  it->second->SetMuted(muted);
}

void RemoteAudioRnnoiseEngine::SetOutputDevice(const std::string& device_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (output_device_id_ == device_id) return;
  output_device_id_ = device_id;
  if (!tracks_.empty() && device_started_) {
    StopPlaybackLocked();
    EnsurePlaybackStartedLocked();
  }
}

void RemoteAudioRnnoiseEngine::RemoveTrack(const std::string& track_id) {
  std::shared_ptr<TrackSink> removed;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = tracks_.find(track_id);
    if (it == tracks_.end()) return;
    removed = std::move(it->second);
    tracks_.erase(it);
    removed->Deactivate();
    RebuildActiveSinksLocked();
    if (tracks_.empty()) {
      StopPlaybackLocked();
    }
  }
  if (removed && removed->track()) {
    removed->track()->RemoveSink(removed.get());
  }
}

void RemoteAudioRnnoiseEngine::Shutdown() {
  std::vector<std::shared_ptr<TrackSink>> removed;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    removed.reserve(tracks_.size());
    for (auto& kv : tracks_) {
      kv.second->Deactivate();
      removed.push_back(std::move(kv.second));
    }
    tracks_.clear();
    RebuildActiveSinksLocked();
    StopPlaybackLocked();
  }
  for (auto& sink : removed) {
    if (sink && sink->track()) {
      sink->track()->RemoveSink(sink.get());
    }
  }
}

}  // namespace flutter_webrtc_plugin

#else

namespace flutter_webrtc_plugin {

RemoteAudioRnnoiseEngine::RemoteAudioRnnoiseEngine() = default;
RemoteAudioRnnoiseEngine::~RemoteAudioRnnoiseEngine() = default;
bool RemoteAudioRnnoiseEngine::IsAvailable() const { return false; }
bool RemoteAudioRnnoiseEngine::SetTrackNoiseSuppression(
    const std::string& /*track_id*/,
    libwebrtc::scoped_refptr<libwebrtc::RTCAudioTrack> /*track*/,
    bool enabled,
    double /*volume*/) {
  return !enabled;
}
bool RemoteAudioRnnoiseEngine::UpdateTrackVolume(
    const std::string& /*track_id*/, double /*volume*/) {
  return false;
}
void RemoteAudioRnnoiseEngine::SetTrackMuted(const std::string& /*track_id*/,
                                             bool /*muted*/) {}
void RemoteAudioRnnoiseEngine::SetOutputDevice(
    const std::string& /*device_id*/) {}
void RemoteAudioRnnoiseEngine::RemoveTrack(const std::string& /*track_id*/) {}
void RemoteAudioRnnoiseEngine::Shutdown() {}

}  // namespace flutter_webrtc_plugin

#endif
