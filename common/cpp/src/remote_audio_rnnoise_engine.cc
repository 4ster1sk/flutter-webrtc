#include "remote_audio_rnnoise_engine.h"
#include "remote_audio_jitter_buffer.h"

#if defined(HAVE_MV_RNNOISE)

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace flutter_webrtc_plugin {

namespace {

constexpr int kSampleRate = MV_RNNOISE_SAMPLE_RATE;        // 48000
constexpr size_t kFrameSize = MV_RNNOISE_FRAME_SIZE;       // 480 (10ms)
constexpr int kSamplesPerMs = kSampleRate / 1000;          // 48
constexpr int kMinJitterBufferMs = 20;
constexpr int kMaxJitterBufferMs = 200;
constexpr float kLimiterKnee = 0.95f;
constexpr float kMaxVolume = 2.0f;

inline int ClampJitterBufferMs(int ms) {
  if (ms < kMinJitterBufferMs) return kMinJitterBufferMs;
  if (ms > kMaxJitterBufferMs) return kMaxJitterBufferMs;
  return ms;
}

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

// 区間統計用の atomic 最小/最大更新（CAS ループ）。
// 高頻度（音声コールバック）から呼ばれるためロックは使わない。
inline void UpdateAtomicMin(std::atomic<size_t>& target, size_t value) {
  size_t prev = target.load(std::memory_order_relaxed);
  while (value < prev) {
    if (target.compare_exchange_weak(prev, value, std::memory_order_relaxed,
                                     std::memory_order_relaxed)) {
      return;
    }
  }
}

inline void UpdateAtomicMax(std::atomic<size_t>& target, size_t value) {
  size_t prev = target.load(std::memory_order_relaxed);
  while (value > prev) {
    if (target.compare_exchange_weak(prev, value, std::memory_order_relaxed,
                                     std::memory_order_relaxed)) {
      return;
    }
  }
}

inline void UpdateAtomicMaxU64(std::atomic<uint64_t>& target, uint64_t value) {
  uint64_t prev = target.load(std::memory_order_relaxed);
  while (value > prev) {
    if (target.compare_exchange_weak(prev, value, std::memory_order_relaxed,
                                     std::memory_order_relaxed)) {
      return;
    }
  }
}

inline int64_t SteadyNowNs() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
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
  static constexpr size_t kRawRingCapacity = 32768;  // ~682ms @ 48kHz (power of 2)
  static constexpr size_t kRawRingMask = kRawRingCapacity - 1;

  TrackSink(RemoteAudioRnnoiseEngine* owner,
            libwebrtc::scoped_refptr<libwebrtc::RTCAudioTrack> track,
            MvRnnoiseState* rnnoise,
            double initial_volume,
            int jitter_buffer_ms)
      : owner_(owner),
        track_(std::move(track)),
        rnnoise_(rnnoise),
        volume_(ClampVolume(initial_volume)),
        muted_(track_ ? !track_->enabled() : false) {
    SetTargetMs(jitter_buffer_ms);
  }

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
      raw_flush_requested_.store(true, std::memory_order_release);
      jitter_buf_.RequestFlush();
    }
    // ミュート解除直後の巨大な gap で target が跳ねないよう、到着間隔の
    // 観測値をリセットする（mute 中の OnData は last_ondata_ns_ を進めるため、
    // 解除時にも 0 にして次の 1 回を gap 計測の対象外にする）。
    last_ondata_ns_.store(0, std::memory_order_relaxed);
    jitter_buf_.ResetProducerGap();
  }

  void Deactivate() { active_.store(false, std::memory_order_release); }

  bool IsMuted() const { return muted_.load(std::memory_order_relaxed); }

  // 目標バッファ長（ms）を即時反映する。次回の MixInto から有効になる。
  void SetTargetMs(int ms) {
    jitter_buf_.SetTargetBuffered(static_cast<size_t>(ms) * kSamplesPerMs);
  }

  // 設定中の目標バッファ長（samples）。MixInto 前の統計表示用。
  size_t TargetBufferedSamples() const {
    return jitter_buf_.target_buffered_samples();
  }

  RemoteAudioJitterBuffer::Stats GetJitterStats() const {
    return jitter_buf_.GetStats();
  }

  // 5 秒区間の producer/consumer レート統計。診断スレッドが 1 度だけ取得し、
  // 取得と同時にカウンタを 0（min は SIZE_MAX）へリセットする。
  // producer: OnData を呼ぶ WebRTC 音声スレッド。consumer: MixInto を呼ぶ
  // miniaudio 再生コールバック。
  struct LiveStats {
    uint64_t pushed_samples = 0;
    uint64_t ondata_calls = 0;
    uint64_t max_gap_ns = 0;
    int last_input_rate = 0;
    uint64_t consumed_samples = 0;
    bool has_cb = false;
    size_t cb_min = 0;
    size_t cb_max = 0;
    bool has_avail = false;
    size_t avail_min = 0;
    size_t avail_max = 0;
  };

  LiveStats TakeLiveStats() {
    LiveStats s;
    s.pushed_samples = pushed_samples_.exchange(0, std::memory_order_relaxed);
    s.ondata_calls = ondata_calls_.exchange(0, std::memory_order_relaxed);
    s.max_gap_ns = max_gap_ns_.exchange(0, std::memory_order_relaxed);
    s.last_input_rate = last_input_rate_.exchange(0, std::memory_order_relaxed);
    s.consumed_samples =
        consumed_samples_.exchange(0, std::memory_order_relaxed);
    const size_t cb_min = cb_min_.exchange(SIZE_MAX, std::memory_order_relaxed);
    const size_t cb_max = cb_max_.exchange(0, std::memory_order_relaxed);
    s.has_cb = cb_min != SIZE_MAX && cb_max >= cb_min;
    s.cb_min = s.has_cb ? cb_min : 0;
    s.cb_max = s.has_cb ? cb_max : 0;
    const size_t avail_min =
        avail_min_.exchange(SIZE_MAX, std::memory_order_relaxed);
    const size_t avail_max = avail_max_.exchange(0, std::memory_order_relaxed);
    s.has_avail = avail_min != SIZE_MAX;
    s.avail_min = s.has_avail ? avail_min : 0;
    s.avail_max = s.has_avail ? avail_max : 0;
    return s;
  }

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
    const int64_t now_ns = SteadyNowNs();
    if (muted_.load(std::memory_order_relaxed)) {
      accum_len_ = 0;
      // ミュート期間を maxGap に含めない（解除直後に巨大な gap を出さない）。
      last_ondata_ns_.store(now_ns, std::memory_order_relaxed);
      return;
    }

    // 診断: 有効な OnData のみを区間集計する（muted/不正データは上で return）。
    const int64_t prev_ns =
        last_ondata_ns_.exchange(now_ns, std::memory_order_relaxed);
    if (prev_ns > 0 && now_ns > prev_ns) {
      UpdateAtomicMaxU64(max_gap_ns_, static_cast<uint64_t>(now_ns - prev_ns));
      // producer の到着間隔（バースト長）を目標バッファ長へ反映する。
      const size_t gap_samples = static_cast<size_t>(
          static_cast<uint64_t>(now_ns - prev_ns) * kSampleRate /
          1000000000ULL);
      jitter_buf_.NotifyProducerGap(gap_samples);
    }
    ondata_calls_.fetch_add(1, std::memory_order_relaxed);
    last_input_rate_.store(sample_rate, std::memory_order_relaxed);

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

    // 診断: デバイスが要求したフレーム数を毎回数える（primed 前の無音でも
    // 「consumer が回っているか」を見たいので primed/muted 判定より前に置く）。
    const size_t avail_now = jitter_buf_.GetStats().available_samples;
    consumed_samples_.fetch_add(frame_count, std::memory_order_relaxed);
    UpdateAtomicMin(cb_min_, frame_count);
    UpdateAtomicMax(cb_max_, frame_count);
    UpdateAtomicMin(avail_min_, avail_now);
    UpdateAtomicMax(avail_max_, avail_now);

    if (muted_.load(std::memory_order_relaxed)) {
      jitter_buf_.FlushImmediate();
      return;
    }

    const float gain = volume_.load(std::memory_order_relaxed);
    jitter_buf_.MixInto(mix_buf, frame_count, gain);
  }

  // Called only from the dedicated RNNoise worker thread.
  // Drains queued 10ms raw PCM frames, runs RNNoise, and pushes to jitter_buf_.
  bool DrainRawToJitterBuffer() {
    if (!active_.load(std::memory_order_acquire)) return false;

    if (raw_flush_requested_.exchange(false, std::memory_order_acq_rel) ||
        muted_.load(std::memory_order_relaxed)) {
      const size_t w = raw_write_idx_.load(std::memory_order_acquire);
      raw_read_idx_.store(w, std::memory_order_release);
      return false;
    }

    bool processed_any = false;
    while (active_.load(std::memory_order_acquire) &&
           !muted_.load(std::memory_order_relaxed)) {
      const size_t r = raw_read_idx_.load(std::memory_order_relaxed);
      const size_t w = raw_write_idx_.load(std::memory_order_acquire);
      if (w - r < kFrameSize) break;

      for (size_t i = 0; i < kFrameSize; ++i) {
        worker_frame_[i] = raw_ring_[(r + i) & kRawRingMask];
      }
      raw_read_idx_.store(r + kFrameSize, std::memory_order_release);

      mv_rnnoise_process_i16(rnnoise_, worker_frame_.data(), kFrameSize);
      if (jitter_buf_.Push(worker_frame_.data(), kFrameSize)) {
        pushed_samples_.fetch_add(kFrameSize, std::memory_order_relaxed);
      }
      processed_any = true;
    }
    return processed_any;
  }

 private:
  bool PushRawFrame(const int16_t* samples, size_t count) {
    const size_t w = raw_write_idx_.load(std::memory_order_relaxed);
    const size_t r = raw_read_idx_.load(std::memory_order_acquire);
    const size_t used = w - r;
    const size_t free_space =
        (used < kRawRingCapacity) ? (kRawRingCapacity - used) : 0;
    if (free_space < count) {
      return false;
    }
    for (size_t i = 0; i < count; ++i) {
      raw_ring_[(w + i) & kRawRingMask] = samples[i];
    }
    raw_write_idx_.store(w + count, std::memory_order_release);
    return true;
  }

  void PushMono48k(const int16_t* samples, size_t count) {
    size_t offset = 0;
    bool pushed_any = false;
    while (offset < count) {
      const size_t need = kFrameSize - accum_len_;
      const size_t take = (std::min)(need, count - offset);
      std::memcpy(accum_.data() + accum_len_, samples + offset,
                  take * sizeof(int16_t));
      accum_len_ += take;
      offset += take;

      if (accum_len_ == kFrameSize) {
        if (PushRawFrame(accum_.data(), kFrameSize)) {
          pushed_any = true;
        }
        accum_len_ = 0;
      }
    }
    if (pushed_any && owner_) {
      owner_->NotifyRnnoiseWorker();
    }
  }

  RemoteAudioRnnoiseEngine* owner_ = nullptr;
  libwebrtc::scoped_refptr<libwebrtc::RTCAudioTrack> track_;
  MvRnnoiseState* rnnoise_ = nullptr;
  std::atomic<float> volume_{1.0f};
  std::atomic<bool> muted_{false};
  std::atomic<bool> active_{true};

  // Lock-free SPSC ring between OnData (WebRTC audio thread) and RNNoise worker.
  std::array<int16_t, kRawRingCapacity> raw_ring_{};
  std::atomic<size_t> raw_read_idx_{0};
  std::atomic<size_t> raw_write_idx_{0};
  std::atomic<bool> raw_flush_requested_{false};
  // Worker-only scratch frame for RNNoise inference.
  std::array<int16_t, kFrameSize> worker_frame_{};

  // Producer-only (WebRTC audio thread) state.
  std::vector<int16_t> mono_scratch_;
  std::vector<int16_t> resample_scratch_;
  std::array<int16_t, kFrameSize> accum_{};
  size_t accum_len_ = 0;
  int last_sample_rate_ = 0;
  double resample_pos_ = 0.0;
  int16_t prev_sample_ = 0;

  // 区間統計（すべて atomic。診断スレッドが TakeLiveStats で exchange する）。
  // producer 側: OnData を呼ぶ WebRTC 音声スレッドのみが更新する。
  std::atomic<uint64_t> pushed_samples_{0};
  std::atomic<uint64_t> ondata_calls_{0};
  std::atomic<uint64_t> max_gap_ns_{0};
  std::atomic<int64_t> last_ondata_ns_{0};
  std::atomic<int> last_input_rate_{0};
  // consumer 側: MixInto を呼ぶ miniaudio 再生コールバックのみが更新する。
  std::atomic<uint64_t> consumed_samples_{0};
  std::atomic<size_t> cb_min_{SIZE_MAX};
  std::atomic<size_t> cb_max_{0};
  std::atomic<size_t> avail_min_{SIZE_MAX};
  std::atomic<size_t> avail_max_{0};

  RemoteAudioJitterBuffer jitter_buf_;
};

RemoteAudioRnnoiseEngine::RemoteAudioRnnoiseEngine() {
  worker_running_.store(true, std::memory_order_relaxed);
  worker_thread_ =
      std::thread(&RemoteAudioRnnoiseEngine::RnnoiseWorkerLoop, this);
  diagnostics_running_.store(true, std::memory_order_relaxed);
  diagnostics_thread_ =
      std::thread(&RemoteAudioRnnoiseEngine::DiagnosticsLoop, this);
}

RemoteAudioRnnoiseEngine::~RemoteAudioRnnoiseEngine() { Shutdown(); }

bool RemoteAudioRnnoiseEngine::IsAvailable() const { return true; }

void RemoteAudioRnnoiseEngine::SetJitterBufferMs(int ms) {
  const int clamped = ClampJitterBufferMs(ms);
  const int prev =
      jitter_buffer_ms_.exchange(clamped, std::memory_order_relaxed);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& kv : tracks_) {
      kv.second->SetTargetMs(clamped);
    }
  }
  // 値を下げた直後は avail が hard_drop_threshold を超え、1 回だけ
  // ハードドロップ（2.5ms クロスフェード）が走ることがある。
  if (prev != clamped) {
    std::cerr << "[RemoteAudioRnnoise] jitter buffer target = " << clamped
              << "ms\n";
  }
}

int RemoteAudioRnnoiseEngine::jitter_buffer_ms() const {
  return jitter_buffer_ms_.load(std::memory_order_relaxed);
}

void RemoteAudioRnnoiseEngine::DiagnosticsLoop() {
  std::unique_lock<std::mutex> lock(diagnostics_mutex_);
  auto last_log = std::chrono::steady_clock::now();
  while (!diagnostics_stop_) {
    const bool stopped = diagnostics_cv_.wait_for(
        lock, std::chrono::seconds(5), [this] { return diagnostics_stop_; });
    if (stopped) break;
    // 実際に経過した秒数から毎秒レートを換算する（wait の遅れを含める）。
    // ログ出力中は診断スレッド用のロックを解放する（mutex_ だけを取る）。
    const auto now = std::chrono::steady_clock::now();
    double interval_s = std::chrono::duration<double>(now - last_log).count();
    last_log = now;
    if (!(interval_s > 0.0)) interval_s = 5.0;
    lock.unlock();
    LogTrackStats(interval_s);
    lock.lock();
  }
}

void RemoteAudioRnnoiseEngine::StopDiagnostics() {
  if (!diagnostics_running_.exchange(false, std::memory_order_acq_rel)) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(diagnostics_mutex_);
    diagnostics_stop_ = true;
  }
  diagnostics_cv_.notify_all();
  // join 中は mutex_ を保持しない（DiagnosticsLoop は mutex_ を取るため）。
  if (diagnostics_thread_.joinable()) {
    diagnostics_thread_.join();
  }
}

void RemoteAudioRnnoiseEngine::NotifyRnnoiseWorker() {
  worker_has_work_.store(true, std::memory_order_release);
  worker_cv_.notify_one();
}

void RemoteAudioRnnoiseEngine::RnnoiseWorkerLoop() {
  std::vector<std::shared_ptr<TrackSink>> local_sinks;
  while (true) {
    {
      std::unique_lock<std::mutex> lock(worker_mutex_);
      auto ready = [this] {
        return worker_stop_ || worker_has_work_.load(std::memory_order_acquire);
      };
      if (local_sinks.empty()) {
        worker_cv_.wait(lock, ready);
      } else {
        // ロックレス通知との境界レースがあっても最大 5ms 以内に起床する。
        worker_cv_.wait_for(lock, std::chrono::milliseconds(5), ready);
      }
      if (worker_stop_) break;
      worker_has_work_.store(false, std::memory_order_relaxed);
    }

    {
      std::lock_guard<std::mutex> lock(worker_sinks_mutex_);
      local_sinks = worker_sinks_;
    }

    bool any_processed = true;
    while (any_processed) {
      any_processed = false;
      for (const auto& sink : local_sinks) {
        if (sink->DrainRawToJitterBuffer()) {
          any_processed = true;
        }
      }
    }
  }
}

void RemoteAudioRnnoiseEngine::StopRnnoiseWorker() {
  if (!worker_running_.exchange(false, std::memory_order_acq_rel)) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(worker_mutex_);
    worker_stop_ = true;
  }
  worker_cv_.notify_all();
  if (worker_thread_.joinable()) {
    worker_thread_.join();
  }
}

void RemoteAudioRnnoiseEngine::LogTrackStats(double interval_s) {
  // ロック保持中は文字列を組み立てるだけにして、stderr の詰まりで mutex_ を
  // 長時間握らないようにする（スライダー変更やトラック追加を待たせない）。
  std::string out;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (interval_s <= 0.0) interval_s = 5.0;
    const auto to_ms = [](size_t samples) {
      return samples / static_cast<size_t>(kSamplesPerMs);
    };
    const auto per_sec = [interval_s](uint64_t value) {
      return static_cast<uint64_t>(static_cast<double>(value) / interval_s);
    };
    for (const auto& kv : tracks_) {
      const auto stats = kv.second->GetJitterStats();
      const auto live = kv.second->TakeLiveStats();
      const size_t target_samples = stats.target_buffered != 0
                                        ? stats.target_buffered
                                        : kv.second->TargetBufferedSamples();
      out += "[RemoteAudioRnnoise] stats track=";
      out += kv.first;
      out += " target=";
      out += std::to_string(to_ms(target_samples));
      out += "ms adaptive=";
      out += std::to_string(to_ms(stats.adaptive_target));
      out += "ms avail=";
      out += std::to_string(to_ms(stats.available_samples));
      out += "ms(min=";
      out += live.has_avail ? std::to_string(to_ms(live.avail_min)) : "-";
      out += ",max=";
      out += live.has_avail ? std::to_string(to_ms(live.avail_max)) : "-";
      out += ") muted=";
      out += kv.second->IsMuted() ? "1" : "0";
      out += " prod=";
      out += std::to_string(per_sec(live.pushed_samples));
      out += "/s cons=";
      out += std::to_string(per_sec(live.consumed_samples));
      out += "/s onData=";
      out += std::to_string(per_sec(live.ondata_calls));
      out += "/s cb=";
      if (live.has_cb) {
        out += std::to_string(live.cb_min);
        out += "-";
        out += std::to_string(live.cb_max);
      } else {
        out += "-";
      }
      out += " maxGap=";
      out += std::to_string(live.max_gap_ns / 1000000ULL);
      out += "ms rate=";
      out += std::to_string(live.last_input_rate);
      out += " underruns=";
      out += std::to_string(stats.underrun_count);
      out += " hardDrops=";
      out += std::to_string(stats.hard_drop_count);
      out += " overflowDrops=";
      out += std::to_string(stats.overflow_drop_count);
      out += "\n";
    }
  }
  if (!out.empty()) {
    std::cerr << out;
  }
}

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
  std::vector<std::shared_ptr<TrackSink>> next_worker = next;
  {
    std::lock_guard<std::mutex> cb_lock(callback_mutex_);
    active_sinks_.swap(next);
  }
  {
    std::lock_guard<std::mutex> w_lock(worker_sinks_mutex_);
    worker_sinks_.swap(next_worker);
  }
  {
    // local_sinks が空で無期限 wait しているワーカーへの取りこぼしを防ぐため、
    // 非 RT 経路のここだけは worker_mutex_ を介して通知する。
    std::lock_guard<std::mutex> lock(worker_mutex_);
    worker_has_work_.store(true, std::memory_order_release);
  }
  worker_cv_.notify_one();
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
  cfg.periods = 3;
  cfg.dataCallback = &RemoteAudioRnnoiseEngine::DataCallback;
  cfg.pUserData = this;
  if (has_matched_id) {
    cfg.playback.pDeviceID = &matched_id;
  }

  mix_scratch_.assign(kFrameSize * 8, 0.0f);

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
  std::cerr << "[RemoteAudioRnnoise] playback started ("
            << ma_get_backend_name(context_.backend)
            << ", internalPeriod="
            << device_.playback.internalPeriodSizeInFrames
            << ", target=" << jitter_buffer_ms_.load(std::memory_order_relaxed)
            << "ms)\n";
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
      const auto stats = removed->GetJitterStats();
      if (stats.underrun_count > 0 || stats.hard_drop_count > 0 ||
          stats.overflow_drop_count > 0) {
        std::cerr << "[RemoteAudioRnnoise] track " << track_id
                  << " stats: underruns=" << stats.underrun_count
                  << " hardDrops=" << stats.hard_drop_count
                  << " overflowDrops=" << stats.overflow_drop_count
                  << " maxFrameCount=" << stats.max_frame_count << "\n";
      }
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

    created = std::make_shared<TrackSink>(
        this, track, state, volume,
        jitter_buffer_ms_.load(std::memory_order_relaxed));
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
  // 診断スレッドと RNNoise ワーカースレッドを先に止めて join する（mutex_ は保持しない）。
  StopDiagnostics();
  StopRnnoiseWorker();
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
void RemoteAudioRnnoiseEngine::SetJitterBufferMs(int ms) {
  // RNNoise 非対応ビルドでは再生経路が無いため、設定値だけ保持する。
  if (ms < 20) {
    ms = 20;
  } else if (ms > 200) {
    ms = 200;
  }
  jitter_buffer_ms_.store(ms, std::memory_order_relaxed);
}
int RemoteAudioRnnoiseEngine::jitter_buffer_ms() const {
  return jitter_buffer_ms_.load(std::memory_order_relaxed);
}

}  // namespace flutter_webrtc_plugin

#endif
