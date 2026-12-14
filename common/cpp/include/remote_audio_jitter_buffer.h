#ifndef FLUTTER_WEBRTC_REMOTE_AUDIO_JITTER_BUFFER_H_
#define FLUTTER_WEBRTC_REMOTE_AUDIO_JITTER_BUFFER_H_

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace flutter_webrtc_plugin {

// Lock-free SPSC jitter buffer whose target follows the producer's burst size,
// with deadband-gated gentle drift compensation and click-free fade/crossfade
// recovery for 48kHz mono int16 PCM streams.
class RemoteAudioJitterBuffer {
 public:
  static constexpr size_t kFrameSize = 480;              // 10ms @ 48kHz
  static constexpr size_t kRingCapacity = 65536;         // ~1365ms (power of 2)
  static constexpr size_t kRingMask = kRingCapacity - 1;
  // 目標バッファ長の下限は実行中に変更できる（デバッグ用）。
  // 実効値は max(設定値, 観測コールバック長 + 30ms, producer バースト長 + 30ms)
  // のため、20ms を設定しても実効値が 20ms を下回ることはない。
  static constexpr size_t kMaxAdaptiveTarget = kFrameSize * 40;  // 400ms
  // NotifyProducerGap 1 回あたりの減衰量（12 samples = 0.25ms）。
  // 10ms ごとの OnData で 1 秒あたり 25ms 減衰し、最大 400ms バースト内の
  // 連続 0ms 通知（39 回）でも減衰は 9.75ms に収まり 30ms マージンを保てる。
  static constexpr size_t kProducerGapDecay = kFrameSize / 40;
  static constexpr size_t kMinTargetBufferedSamples = kFrameSize * 2;   // 20ms
  static constexpr size_t kMaxTargetBufferedSamples = kFrameSize * 20;  // 200ms
  static constexpr size_t kDefaultTargetBufferedSamples =
      kFrameSize * 4;                                                // 40ms
  static constexpr size_t kMaxObservedFrameCount = kFrameSize * 8; // 80ms
  static constexpr size_t kDeadbandLowMargin = kFrameSize;         // 10ms
  static constexpr size_t kDeadbandHighMargin = kFrameSize * 2;    // 20ms
  static constexpr size_t kHardDropMinThreshold = kFrameSize * 12; // 120ms
  static constexpr size_t kHardDropExtraMargin = kFrameSize * 8;   // 80ms
  static constexpr size_t kFadeSamples = 120;                      // 2.5ms
  static constexpr double kMinRateAdjust = 0.002;                  // 0.2%
  static constexpr double kMaxRateAdjust = 0.015;                  // 1.5%
  static constexpr double kRateSlopePerSample = 0.75 / 48000.0;

  struct Stats {
    uint64_t underrun_count = 0;
    uint64_t hard_drop_count = 0;
    uint64_t overflow_drop_count = 0;
    size_t max_frame_count = 0;
    size_t available_samples = 0;
    // 直近の MixInto で使われた実効目標バッファ長（samples）。
    size_t target_buffered = 0;
    // 直近の適応分（producer バースト追従のみ）の値（samples）。ログ用。
    size_t adaptive_target = 0;
  };

  RemoteAudioJitterBuffer() = default;

  // May be called from any thread (e.g., a settings change on the UI thread).
  // 目標バッファ長の下限を samples 単位で指定する。範囲外は clamp する。
  // 実効値は次回以降の MixInto で
  // max(設定値, 観測コールバック長 + 30ms, producer バースト長 + 30ms) となる。
  void SetTargetBuffered(size_t samples) {
    if (samples < kMinTargetBufferedSamples) {
      samples = kMinTargetBufferedSamples;
    } else if (samples > kMaxTargetBufferedSamples) {
      samples = kMaxTargetBufferedSamples;
    }
    target_buffered_.store(samples, std::memory_order_relaxed);
  }

  size_t target_buffered_samples() const {
    return target_buffered_.load(std::memory_order_relaxed);
  }

  // May be called from any thread (producer の OnData / consumer の MixInto)。
  // 観測した producer の到着間隔（samples）を通知する。即時に上がり、
  // 呼び出し 1 回あたり 1ms ずつ緩やかに減衰する。
  // samples は上限（400ms）に clamp して保存し、0 のときも減衰だけ進める
  // （バースト中に減衰が止まらないようにするため）。
  void NotifyProducerGap(size_t samples) {
    const size_t clamped = (std::min)(samples, kMaxAdaptiveTarget);
    size_t cur = observed_producer_gap_.load(std::memory_order_relaxed);
    do {
      const size_t decayed =
          (cur > kProducerGapDecay) ? (cur - kProducerGapDecay) : 0;
      const size_t next = (std::max)(decayed, clamped);
      if (observed_producer_gap_.compare_exchange_weak(
              cur, next, std::memory_order_relaxed,
              std::memory_order_relaxed)) {
        return;
      }
    } while (true);
  }

  // ミュート解除時などに適応状態を捨てる。任意のスレッドから呼べる。
  void ResetProducerGap() {
    observed_producer_gap_.store(0, std::memory_order_relaxed);
    starving_.store(false, std::memory_order_relaxed);
  }

  // Producer-only (WebRTC audio thread).
  bool Push(const int16_t* samples, size_t count) {
    if (!samples || count == 0) return true;
    const size_t w = write_idx_.load(std::memory_order_relaxed);
    const size_t r = read_idx_.load(std::memory_order_acquire);
    const size_t used = w - r;
    const size_t free_space =
        (used < kRingCapacity) ? (kRingCapacity - used) : 0;
    if (free_space < count) {
      overflow_drop_count_.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    for (size_t i = 0; i < count; ++i) {
      ring_[(w + i) & kRingMask] = samples[i];
    }
    write_idx_.store(w + count, std::memory_order_release);
    return true;
  }

  // May be called from any thread (e.g., on mute).
  void RequestFlush() { flush_requested_.store(true, std::memory_order_release); }

  // Consumer-only (audio playback callback thread).
  void FlushImmediate() {
    const size_t w = write_idx_.load(std::memory_order_acquire);
    read_idx_.store(w, std::memory_order_release);
    primed_ = false;
    read_frac_ = 0.0;
    fade_in_remaining_ = 0;
    xfade_remaining_ = 0;
    xfade_total_ = 0;
    starving_.store(false, std::memory_order_relaxed);
  }

  // Consumer-only (audio playback callback thread).
  // Mixes `frame_count` samples into `mix_buf` scaled by `gain`.
  void MixInto(float* mix_buf, size_t frame_count, float gain) {
    if (!mix_buf || frame_count == 0) return;

    if (flush_requested_.exchange(false, std::memory_order_acq_rel)) {
      FlushImmediate();
    }

    if (frame_count > observed_max_frame_count_) {
      observed_max_frame_count_ =
          (std::min)(frame_count, kMaxObservedFrameCount);
      max_frame_count_.store(observed_max_frame_count_,
                             std::memory_order_relaxed);
    }

    const size_t observed_gap =
        observed_producer_gap_.load(std::memory_order_relaxed);
    const size_t adaptive =
        (std::min)(observed_gap + kFrameSize * 3, kMaxAdaptiveTarget);
    const size_t target_buffered =
        (std::max)({target_buffered_.load(std::memory_order_relaxed),
                    observed_max_frame_count_ + kFrameSize * 3,
                    adaptive});
    last_target_buffered_.store(target_buffered, std::memory_order_relaxed);
    last_adaptive_target_.store(adaptive, std::memory_order_relaxed);
    // producer のバースト振幅が 80ms を超える場合は、その分だけハードドロップの
    // 余裕を広げる（定常バーストで hard drop が再発しないように）。
    const size_t burst_headroom =
        (std::max)(kHardDropExtraMargin, observed_gap);
    const size_t hard_drop_threshold =
        (std::max)(kHardDropMinThreshold, target_buffered + burst_headroom);

    size_t r = read_idx_.load(std::memory_order_relaxed);
    const size_t w = write_idx_.load(std::memory_order_acquire);
    size_t avail = w - r;

    bool just_primed = false;
    if (!primed_) {
      if (avail < target_buffered) {
        return;
      }
      primed_ = true;
      just_primed = true;
      read_frac_ = 0.0;
      fade_in_remaining_ = kFadeSamples;
      xfade_remaining_ = 0;
      xfade_total_ = 0;
      // 初回バーストは gap 未観測（observed_gap==0）のまま届くため、
      // 120ms 超の初回バーストを直後に hard drop しないよう初回在庫を反映する。
      if (observed_gap == 0 && avail > hard_drop_threshold) {
        NotifyProducerGap(avail);
      }
    }

    if (!just_primed && avail > hard_drop_threshold) {
      const size_t new_r = w - target_buffered;
      const size_t xfade_len = (std::min)(kFadeSamples, avail);
      for (size_t i = 0; i < xfade_len; ++i) {
        xfade_old_[i] = ring_[(r + i) & kRingMask];
      }
      xfade_total_ = xfade_len;
      xfade_remaining_ = xfade_len;
      r = new_r;
      avail = w - r;
      read_frac_ = 0.0;
      hard_drop_count_.fetch_add(1, std::memory_order_relaxed);
    }

    if (avail == 0) {
      // 再プリロールはしない。データが戻ったら 2.5ms のフェードインで即復帰する。
      read_frac_ = 0.0;
      fade_in_remaining_ = kFadeSamples;
      // 無音区間の立ち上がりだけを 1 回として数える。
      if (!starving_.exchange(true, std::memory_order_relaxed)) {
        underrun_count_.fetch_add(1, std::memory_order_relaxed);
      }
      return;
    }

    const size_t low_band = (target_buffered > kDeadbandLowMargin)
                                ? (target_buffered - kDeadbandLowMargin)
                                : 0;
    const size_t high_band = target_buffered + kDeadbandHighMargin;

    double rate = 1.0;
    if (avail > high_band) {
      const double excess = static_cast<double>(avail - high_band);
      const double adj =
          (std::max)(kMinRateAdjust,
                     (std::min)(kMaxRateAdjust, excess * kRateSlopePerSample));
      rate = 1.0 + adj;
    } else if (avail < low_band) {
      const double deficit = static_cast<double>(low_band - avail);
      const double adj =
          (std::max)(kMinRateAdjust,
                     (std::min)(kMaxRateAdjust, deficit * kRateSlopePerSample));
      rate = 1.0 - adj;
    }

    const bool apply_gain = gain > 0.0001f;
    const float scale = gain / 32768.0f;

    if (rate == 1.0 && read_frac_ < 1e-6) {
      const size_t to_read = (std::min)(frame_count, avail);
      const bool underrun = to_read < frame_count;
      const size_t fade_out_len =
          underrun ? (std::min)(to_read, kFadeSamples) : 0;
      const size_t fade_out_start = to_read - fade_out_len;

      for (size_t i = 0; i < to_read; ++i) {
        float s = static_cast<float>(ring_[(r + i) & kRingMask]);
        s = ApplyTransitions(s, i, underrun, fade_out_start, fade_out_len);
        if (apply_gain) {
          mix_buf[i] += s * scale;
        }
      }

      read_idx_.store(r + to_read, std::memory_order_release);
      read_frac_ = 0.0;
      if (underrun) {
        // 再プリロールはしない。次のデータでフェードインして即復帰する。
        fade_in_remaining_ = kFadeSamples;
        if (!starving_.exchange(true, std::memory_order_relaxed)) {
          underrun_count_.fetch_add(1, std::memory_order_relaxed);
        }
      } else {
        starving_.store(false, std::memory_order_relaxed);
      }
      return;
    }

    double pos = read_frac_;
    size_t max_out = 0;
    if (pos < static_cast<double>(avail)) {
      const double span = static_cast<double>(avail) - 1e-9 - pos;
      if (span >= 0.0) {
        max_out = static_cast<size_t>(std::floor(span / rate)) + 1;
        if (max_out > frame_count) {
          max_out = frame_count;
        }
      }
    }

    const bool underrun = max_out < frame_count;
    const size_t fade_out_len = underrun ? (std::min)(max_out, kFadeSamples) : 0;
    const size_t fade_out_start = max_out - fade_out_len;

    for (size_t i = 0; i < max_out; ++i) {
      const size_t idx = static_cast<size_t>(pos);
      const double frac = pos - static_cast<double>(idx);
      const float s0 = static_cast<float>(ring_[(r + idx) & kRingMask]);
      const float s1 = (idx + 1 < avail)
                           ? static_cast<float>(ring_[(r + idx + 1) & kRingMask])
                           : s0;
      float s = s0 + static_cast<float>(frac) * (s1 - s0);
      s = ApplyTransitions(s, i, underrun, fade_out_start, fade_out_len);
      if (apply_gain) {
        mix_buf[i] += s * scale;
      }
      pos += rate;
    }

    size_t advance = static_cast<size_t>(pos);
    if (advance > avail) {
      advance = avail;
      pos = static_cast<double>(avail);
    }
    read_frac_ = pos - static_cast<double>(advance);
    if (rate == 1.0 && read_frac_ < 1e-4) {
      read_frac_ = 0.0;
    }
    read_idx_.store(r + advance, std::memory_order_release);

    if (underrun) {
      // 再プリロールはしない。次のデータでフェードインして即復帰する。
      read_frac_ = 0.0;
      fade_in_remaining_ = kFadeSamples;
      if (!starving_.exchange(true, std::memory_order_relaxed)) {
        underrun_count_.fetch_add(1, std::memory_order_relaxed);
      }
    } else {
      starving_.store(false, std::memory_order_relaxed);
    }
  }

  Stats GetStats() const {
    const size_t w = write_idx_.load(std::memory_order_acquire);
    const size_t r = read_idx_.load(std::memory_order_acquire);
    Stats s;
    s.underrun_count = underrun_count_.load(std::memory_order_relaxed);
    s.hard_drop_count = hard_drop_count_.load(std::memory_order_relaxed);
    s.overflow_drop_count = overflow_drop_count_.load(std::memory_order_relaxed);
    s.max_frame_count = max_frame_count_.load(std::memory_order_relaxed);
    s.available_samples = w - r;
    s.target_buffered = last_target_buffered_.load(std::memory_order_relaxed);
    s.adaptive_target =
        last_adaptive_target_.load(std::memory_order_relaxed);
    return s;
  }

 private:
  inline float ApplyTransitions(float s,
                                size_t sample_idx,
                                bool underrun,
                                size_t fade_out_start,
                                size_t fade_out_len) {
    if (xfade_remaining_ > 0 && xfade_total_ > 0) {
      const size_t xfade_idx = xfade_total_ - xfade_remaining_;
      const float alpha =
          static_cast<float>(xfade_idx + 1) / static_cast<float>(xfade_total_);
      const float old_s = static_cast<float>(xfade_old_[xfade_idx]);
      s = old_s * (1.0f - alpha) + s * alpha;
      --xfade_remaining_;
    }
    if (fade_in_remaining_ > 0) {
      const size_t fi_idx = kFadeSamples - fade_in_remaining_;
      const float gain_in =
          static_cast<float>(fi_idx + 1) / static_cast<float>(kFadeSamples);
      s *= gain_in;
      --fade_in_remaining_;
    }
    if (underrun && fade_out_len > 0 && sample_idx >= fade_out_start) {
      const size_t rem = fade_out_len - (sample_idx - fade_out_start);
      const float gain_out =
          static_cast<float>(rem - 1) / static_cast<float>(fade_out_len);
      s *= gain_out;
    }
    return s;
  }

  std::array<int16_t, kRingCapacity> ring_{};
  std::atomic<size_t> read_idx_{0};
  std::atomic<size_t> write_idx_{0};
  std::atomic<bool> flush_requested_{false};

  std::atomic<uint64_t> underrun_count_{0};
  std::atomic<uint64_t> hard_drop_count_{0};
  std::atomic<uint64_t> overflow_drop_count_{0};
  std::atomic<size_t> max_frame_count_{kFrameSize};
  // 目標バッファ長の下限（samples）。任意のスレッドから変更できる。
  std::atomic<size_t> target_buffered_{kDefaultTargetBufferedSamples};
  // 観測した producer の到着間隔（samples）。producer/consumer どちらからも
  // 更新され得るため atomic。即時上昇・緩やか減衰。
  std::atomic<size_t> observed_producer_gap_{0};
  // 直近の実効目標バッファ長（stats 用、consumer が書き込む）。
  std::atomic<size_t> last_target_buffered_{kDefaultTargetBufferedSamples};
  // 直近の適応分（producer バースト追従のみ）の値（stats 用）。
  std::atomic<size_t> last_adaptive_target_{0};

  // Consumer-only state.
  bool primed_ = false;
  size_t observed_max_frame_count_ = kFrameSize;
  double read_frac_ = 0.0;
  size_t fade_in_remaining_ = 0;
  std::array<int16_t, kFadeSamples> xfade_old_{};
  size_t xfade_remaining_ = 0;
  size_t xfade_total_ = 0;
  // 無音（アンダーラン）区間の継続中フラグ。立ち上がりだけを数えるために使う。
  // ResetProducerGap が他スレッドからも触るため atomic にしている。
  std::atomic<bool> starving_{false};
};

}  // namespace flutter_webrtc_plugin

#endif  // FLUTTER_WEBRTC_REMOTE_AUDIO_JITTER_BUFFER_H_
