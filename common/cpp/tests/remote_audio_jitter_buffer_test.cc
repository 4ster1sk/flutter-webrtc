#include "remote_audio_jitter_buffer.h"

#include <cassert>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <vector>

using flutter_webrtc_plugin::RemoteAudioJitterBuffer;

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kSampleRate = 48000.0;

int16_t SineSample(uint64_t index, double freq_hz = 440.0, double amp = 12000.0) {
  const double v = amp * std::sin(2.0 * kPi * freq_hz * static_cast<double>(index) / kSampleRate);
  return static_cast<int16_t>(std::lrint(v));
}

void FillSine(std::vector<int16_t>& buf, uint64_t& phase) {
  for (auto& s : buf) {
    s = SineSample(phase++);
  }
}

void TestPipeWireQuantum1024Continuous() {
  RemoteAudioJitterBuffer jb;
  std::vector<int16_t> in_frame(480);
  std::vector<float> out_frame(1024);

  uint64_t phase = 0;
  double prod_time = 0.0;
  double cons_time = 0.0;
  const double prod_step = 480.0 / kSampleRate;
  const double cons_step = 1024.0 / kSampleRate;
  size_t non_zero_callbacks = 0;

  // Simulate 10 seconds of 480-sample WebRTC frames vs 1024-sample PipeWire callbacks.
  while (cons_time < 10.0) {
    if (prod_time <= cons_time) {
      FillSine(in_frame, phase);
      assert(jb.Push(in_frame.data(), in_frame.size()));
      prod_time += prod_step;
    } else {
      std::fill(out_frame.begin(), out_frame.end(), 0.0f);
      jb.MixInto(out_frame.data(), out_frame.size(), 1.0f);
      double energy = 0.0;
      for (float v : out_frame) energy += v * v;
      if (energy > 1e-3) ++non_zero_callbacks;
      cons_time += cons_step;
    }
  }

  const auto stats = jb.GetStats();
  assert(stats.underrun_count == 0);
  assert(stats.hard_drop_count == 0);
  assert(stats.overflow_drop_count == 0);
  assert(stats.max_frame_count == 1024);
  assert(non_zero_callbacks > 450);  // ~468 callbacks in 10s minus initial preroll
  std::cout << "[PASS] TestPipeWireQuantum1024Continuous (callbacks="
            << non_zero_callbacks << ", avail=" << stats.available_samples << ")\n";
}

void TestVariableCallbackSizes() {
  RemoteAudioJitterBuffer jb;
  std::vector<int16_t> in_frame(480);
  const std::vector<size_t> sizes = {480, 960, 1024, 1920, 512, 1440};

  uint64_t phase = 0;
  double prod_time = 0.0;
  double cons_time = 0.0;
  size_t size_idx = 0;

  // Warmup and run for 10 seconds with fluctuating callback sizes.
  while (cons_time < 10.0) {
    const size_t cb_size = sizes[size_idx % sizes.size()];
    if (prod_time <= cons_time) {
      FillSine(in_frame, phase);
      assert(jb.Push(in_frame.data(), in_frame.size()));
      prod_time += 480.0 / kSampleRate;
    } else {
      std::vector<float> out_frame(cb_size, 0.0f);
      jb.MixInto(out_frame.data(), cb_size, 1.0f);
      cons_time += static_cast<double>(cb_size) / kSampleRate;
      ++size_idx;
    }
  }

  const auto stats = jb.GetStats();
  // アンダーランしても再プリロールしないため、コールバック長の変動で
  // 無音区間が発生しない。
  assert(stats.underrun_count == 0);
  assert(stats.hard_drop_count == 0);
  assert(stats.overflow_drop_count == 0);
  assert(stats.max_frame_count == 1920);
  std::cout << "[PASS] TestVariableCallbackSizes (underruns="
            << stats.underrun_count << ", avail=" << stats.available_samples << ")\n";
}

void TestClockDriftCompensation(double drift_ratio, const char* label) {
  RemoteAudioJitterBuffer jb;
  std::vector<int16_t> in_frame(480);
  std::vector<float> out_frame(1024);

  uint64_t phase = 0;
  double prod_time = 0.0;
  double cons_time = 0.0;
  // Producer runs at 1.0, consumer runs at (1.0 + drift_ratio).
  const double prod_step = 480.0 / kSampleRate;
  const double cons_step = (1024.0 / kSampleRate) / (1.0 + drift_ratio);

  // Simulate 60 seconds with +/-0.5% clock mismatch.
  while (cons_time < 60.0) {
    if (prod_time <= cons_time) {
      FillSine(in_frame, phase);
      assert(jb.Push(in_frame.data(), in_frame.size()));
      prod_time += prod_step;
    } else {
      std::fill(out_frame.begin(), out_frame.end(), 0.0f);
      jb.MixInto(out_frame.data(), out_frame.size(), 1.0f);
      cons_time += cons_step;
    }
  }

  const auto stats = jb.GetStats();
  assert(stats.underrun_count == 0);
  assert(stats.hard_drop_count == 0);
  assert(stats.overflow_drop_count == 0);
  assert(stats.available_samples >= 480);
  assert(stats.available_samples <= 4800);
  std::cout << "[PASS] TestClockDriftCompensation(" << label
            << ") avail=" << stats.available_samples << "\n";
}

void TestBurstOverflowCrossfadeRecovery() {
  RemoteAudioJitterBuffer jb;
  std::vector<int16_t> in_frame(480);
  std::vector<float> out_frame(480);
  uint64_t phase = 0;

  // Prime normally.
  for (int i = 0; i < 6; ++i) {
    FillSine(in_frame, phase);
    assert(jb.Push(in_frame.data(), in_frame.size()));
  }
  std::fill(out_frame.begin(), out_frame.end(), 0.0f);
  jb.MixInto(out_frame.data(), out_frame.size(), 1.0f);

  // Inject a 160ms burst (16 frames = 7680 samples) to force a hard-drop recovery.
  for (int i = 0; i < 16; ++i) {
    FillSine(in_frame, phase);
    assert(jb.Push(in_frame.data(), in_frame.size()));
  }

  std::fill(out_frame.begin(), out_frame.end(), 0.0f);
  jb.MixInto(out_frame.data(), out_frame.size(), 1.0f);
  const auto stats = jb.GetStats();
  assert(stats.hard_drop_count == 1);
  assert(stats.underrun_count == 0);
  assert(stats.available_samples < 3000);
  std::cout << "[PASS] TestBurstOverflowCrossfadeRecovery (avail="
            << stats.available_samples << ")\n";
}

void TestFlushAndFadeIn() {
  RemoteAudioJitterBuffer jb;
  std::vector<int16_t> in_frame(480, 16000);  // constant DC signal
  std::vector<float> out_frame(480, 0.0f);

  for (int i = 0; i < 5; ++i) {
    assert(jb.Push(in_frame.data(), in_frame.size()));
  }
  jb.RequestFlush();
  jb.MixInto(out_frame.data(), out_frame.size(), 1.0f);
  // Flushed -> should output silence.
  for (float v : out_frame) {
    assert(v == 0.0f);
  }

  // Re-prime and verify smooth fade-in ramp from near-zero to steady level.
  for (int i = 0; i < 5; ++i) {
    assert(jb.Push(in_frame.data(), in_frame.size()));
  }
  std::fill(out_frame.begin(), out_frame.end(), 0.0f);
  jb.MixInto(out_frame.data(), out_frame.size(), 1.0f);
  assert(out_frame[0] > 0.0f && out_frame[0] < 0.05f);
  assert(out_frame[RemoteAudioJitterBuffer::kFadeSamples] > 0.45f);
  std::cout << "[PASS] TestFlushAndFadeIn\n";
}

// 既定（未設定）では実効 target が 40ms になること。
void TestDefaultTargetBufferedIs40ms() {
  RemoteAudioJitterBuffer jb;
  assert(jb.target_buffered_samples() ==
         RemoteAudioJitterBuffer::kDefaultTargetBufferedSamples);
  assert(RemoteAudioJitterBuffer::kDefaultTargetBufferedSamples == 480 * 4);

  std::vector<int16_t> in_frame(480);
  std::vector<float> out_frame(480);
  uint64_t phase = 0;
  for (int i = 0; i < 5; ++i) {
    FillSine(in_frame, phase);
    assert(jb.Push(in_frame.data(), in_frame.size()));
  }
  std::fill(out_frame.begin(), out_frame.end(), 0.0f);
  jb.MixInto(out_frame.data(), out_frame.size(), 1.0f);

  // 観測コールバック長 480 (10ms) + 30ms = 40ms なので既定値と一致する。
  const auto stats = jb.GetStats();
  assert(stats.target_buffered == 1920);
  assert(stats.underrun_count == 0);
  std::cout << "[PASS] TestDefaultTargetBufferedIs40ms (target="
            << stats.target_buffered << ")\n";
}

// target を設定した状態で producer が 150ms 停止したときの挙動を確かめる。
void RunProducerStopTest(size_t target_samples,
                         bool expect_underrun,
                         const char* label) {
  RemoteAudioJitterBuffer jb;
  jb.SetTargetBuffered(target_samples);
  assert(jb.target_buffered_samples() == target_samples);

  std::vector<int16_t> in_frame(480);
  std::vector<float> out_frame(480);
  uint64_t phase = 0;

  // 目標値をわずかに超えるまで積んでから再生を開始する。
  const size_t prime_frames = target_samples / in_frame.size() + 1;
  for (size_t i = 0; i < prime_frames; ++i) {
    FillSine(in_frame, phase);
    assert(jb.Push(in_frame.data(), in_frame.size()));
  }
  std::fill(out_frame.begin(), out_frame.end(), 0.0f);
  jb.MixInto(out_frame.data(), out_frame.size(), 1.0f);

  const auto primed = jb.GetStats();
  assert(primed.target_buffered == target_samples);

  // producer を 150ms（480 samples x 15 callback）止める。
  for (int i = 0; i < 15; ++i) {
    std::fill(out_frame.begin(), out_frame.end(), 0.0f);
    jb.MixInto(out_frame.data(), out_frame.size(), 1.0f);
  }

  const auto stats = jb.GetStats();
  if (expect_underrun) {
    // アンダーランは「無音区間の立ち上がり」だけを数えるので 1 回になる。
    assert(stats.underrun_count == 1);
  } else {
    assert(stats.underrun_count == 0);
    assert(stats.available_samples > 0);
  }
  std::cout << "[PASS] " << label << " (underruns=" << stats.underrun_count
            << ", avail=" << stats.available_samples << ")\n";
}

void TestTargetBufferedClamp() {
  RemoteAudioJitterBuffer jb;
  jb.SetTargetBuffered(0);
  assert(jb.target_buffered_samples() ==
         RemoteAudioJitterBuffer::kMinTargetBufferedSamples);
  assert(RemoteAudioJitterBuffer::kMinTargetBufferedSamples == 480 * 2);

  jb.SetTargetBuffered(1);
  assert(jb.target_buffered_samples() ==
         RemoteAudioJitterBuffer::kMinTargetBufferedSamples);

  jb.SetTargetBuffered(480 * 20 + 1);
  assert(jb.target_buffered_samples() ==
         RemoteAudioJitterBuffer::kMaxTargetBufferedSamples);
  assert(RemoteAudioJitterBuffer::kMaxTargetBufferedSamples == 480 * 20);

  jb.SetTargetBuffered(999999);
  assert(jb.target_buffered_samples() ==
         RemoteAudioJitterBuffer::kMaxTargetBufferedSamples);

  jb.SetTargetBuffered(480 * 10);
  assert(jb.target_buffered_samples() == 480 * 10);
  std::cout << "[PASS] TestTargetBufferedClamp\n";
}

// プライム済みのバッファでも、途中の目標値変更が次の MixInto から効くこと。
void TestTargetChangeWhilePrimed() {
  RemoteAudioJitterBuffer jb;
  std::vector<int16_t> in_frame(480);
  std::vector<float> out_frame(480);
  uint64_t phase = 0;

  for (int i = 0; i < 5; ++i) {
    FillSine(in_frame, phase);
    assert(jb.Push(in_frame.data(), in_frame.size()));
  }
  std::fill(out_frame.begin(), out_frame.end(), 0.0f);
  jb.MixInto(out_frame.data(), out_frame.size(), 1.0f);
  assert(jb.GetStats().target_buffered == 1920);

  // 再生中に 100ms へ上げる。
  jb.SetTargetBuffered(480 * 10);
  std::fill(out_frame.begin(), out_frame.end(), 0.0f);
  jb.MixInto(out_frame.data(), out_frame.size(), 1.0f);
  assert(jb.GetStats().target_buffered == 480 * 10);

  // 再生中に 20ms へ下げても、観測 10ms + 30ms = 40ms が下限になる。
  jb.SetTargetBuffered(480 * 2);
  std::fill(out_frame.begin(), out_frame.end(), 0.0f);
  jb.MixInto(out_frame.data(), out_frame.size(), 1.0f);
  assert(jb.GetStats().target_buffered == 1920);

  std::cout << "[PASS] TestTargetChangeWhilePrimed\n";
}

// producer の到着間隔（バースト長）に実効 target が追従すること。
void TestAdaptiveTargetFollowsProducerBursts() {
  RemoteAudioJitterBuffer jb;
  std::vector<int16_t> in_frame(480);
  std::vector<float> out_frame(480);
  uint64_t phase = 0;

  // 120ms バースト（12 フレーム = 5760 samples）を通知すると、
  // 実効 target は 5760 + 1440 (30ms) = 7200 (150ms) になる。
  jb.NotifyProducerGap(5760);
  for (int i = 0; i < 12; ++i) {
    FillSine(in_frame, phase);
    assert(jb.Push(in_frame.data(), in_frame.size()));
  }
  std::fill(out_frame.begin(), out_frame.end(), 0.0f);
  jb.MixInto(out_frame.data(), out_frame.size(), 1.0f);
  auto stats = jb.GetStats();
  assert(stats.target_buffered == 7200);
  assert(stats.adaptive_target == 7200);
  assert(stats.underrun_count == 0);

  // 150ms まで貯めてプライムする（12 + 3 フレーム）。
  for (int i = 0; i < 3; ++i) {
    FillSine(in_frame, phase);
    assert(jb.Push(in_frame.data(), in_frame.size()));
  }
  std::fill(out_frame.begin(), out_frame.end(), 0.0f);
  jb.MixInto(out_frame.data(), out_frame.size(), 1.0f);
  stats = jb.GetStats();
  assert(stats.target_buffered == 7200);

  // 120ms バーストを 3 サイクル流す。各サイクルは「前のバーストを 120ms かけて
  // 消費し、境界で次の 12 フレームをまとめて受け取る」形。
  for (int cycle = 0; cycle < 3; ++cycle) {
    for (int i = 0; i < 12; ++i) {
      std::fill(out_frame.begin(), out_frame.end(), 0.0f);
      jb.MixInto(out_frame.data(), out_frame.size(), 1.0f);
    }
    for (int i = 0; i < 12; ++i) {
      FillSine(in_frame, phase);
      assert(jb.Push(in_frame.data(), in_frame.size()));
    }
  }
  stats = jb.GetStats();
  assert(stats.underrun_count == 0);
  assert(stats.hard_drop_count == 0);
  assert(stats.target_buffered == 7200);
  std::cout << "[PASS] TestAdaptiveTargetFollowsProducerBursts (target="
            << stats.target_buffered << ", avail=" << stats.available_samples
            << ")\n";

  // 到着間隔が 480 (10ms) に戻ると、通知 1 回あたり 12 samples (0.25ms) ずつ
  // 減衰し、設定下限 1920 (40ms) まで戻ること。
  // (7200 - 1920) / 12 = 440 回で下限に達する。
  size_t last = stats.target_buffered;
  for (int i = 0; i < 500; ++i) {
    jb.NotifyProducerGap(480);
    std::fill(out_frame.begin(), out_frame.end(), 0.0f);
    jb.MixInto(out_frame.data(), out_frame.size(), 1.0f);
    const size_t target = jb.GetStats().target_buffered;
    assert(target <= last);
    last = target;
  }
  assert(last == RemoteAudioJitterBuffer::kDefaultTargetBufferedSamples);
  std::cout << "[PASS] TestAdaptiveTargetFollowsProducerBursts decayed target="
            << last << "\n";
}

// アンダーランしても再プリロールせず、次のデータで即復帰すること。
void TestUnderrunDoesNotDeprime() {
  RemoteAudioJitterBuffer jb;
  jb.SetTargetBuffered(RemoteAudioJitterBuffer::kDefaultTargetBufferedSamples);
  std::vector<int16_t> in_frame(480);
  std::vector<float> out_frame(480, 0.0f);
  uint64_t phase = 0;

  for (int i = 0; i < 5; ++i) {
    FillSine(in_frame, phase);
    assert(jb.Push(in_frame.data(), in_frame.size()));
  }
  jb.MixInto(out_frame.data(), out_frame.size(), 1.0f);

  // producer を 150ms 止める。無音区間の立ち上がりだけを数えるので 1 回。
  for (int i = 0; i < 15; ++i) {
    std::fill(out_frame.begin(), out_frame.end(), 0.0f);
    jb.MixInto(out_frame.data(), out_frame.size(), 1.0f);
  }
  assert(jb.GetStats().underrun_count == 1);

  // 2 フレーム (20ms) だけ戻せば、target (40ms) まで待たずに出力が再開する。
  for (int i = 0; i < 2; ++i) {
    FillSine(in_frame, phase);
    assert(jb.Push(in_frame.data(), in_frame.size()));
  }
  std::fill(out_frame.begin(), out_frame.end(), 0.0f);
  jb.MixInto(out_frame.data(), out_frame.size(), 1.0f);

  double energy = 0.0;
  for (float v : out_frame) energy += v * v;
  assert(energy > 1e-3);
  const auto stats = jb.GetStats();
  assert(stats.available_samples <
         RemoteAudioJitterBuffer::kDefaultTargetBufferedSamples);
  std::cout << "[PASS] TestUnderrunDoesNotDeprime (underruns="
            << stats.underrun_count << ", avail=" << stats.available_samples
            << ")\n";
}

// adaptive_target は「適応分のみ」、target_buffered は設定値との max を表すこと。
void TestAdaptiveTargetIsAdaptivePortion() {
  RemoteAudioJitterBuffer jb;
  jb.SetTargetBuffered(480 * 20);  // 200ms の下限
  jb.NotifyProducerGap(5760);     // 120ms バースト

  std::vector<int16_t> in_frame(480);
  std::vector<float> out_frame(480);
  uint64_t phase = 0;
  for (int i = 0; i < 25; ++i) {
    FillSine(in_frame, phase);
    assert(jb.Push(in_frame.data(), in_frame.size()));
  }
  std::fill(out_frame.begin(), out_frame.end(), 0.0f);
  jb.MixInto(out_frame.data(), out_frame.size(), 1.0f);

  const auto stats = jb.GetStats();
  assert(stats.adaptive_target == 5760 + 1440);   // 適応分のみ
  assert(stats.target_buffered == 480 * 20);      // 設定下限の方が大きい
  std::cout << "[PASS] TestAdaptiveTargetIsAdaptivePortion (adaptive="
            << stats.adaptive_target << ", target=" << stats.target_buffered
            << ")\n";
}

// NotifyProducerGap の保存値が上限（400ms）で clamp されること。
void TestAdaptiveTargetClamp() {
  RemoteAudioJitterBuffer jb;
  jb.NotifyProducerGap(RemoteAudioJitterBuffer::kMaxAdaptiveTarget * 2);

  std::vector<int16_t> in_frame(480);
  std::vector<float> out_frame(480);
  uint64_t phase = 0;
  for (int i = 0; i < 45; ++i) {
    FillSine(in_frame, phase);
    assert(jb.Push(in_frame.data(), in_frame.size()));
  }
  std::fill(out_frame.begin(), out_frame.end(), 0.0f);
  jb.MixInto(out_frame.data(), out_frame.size(), 1.0f);

  const auto stats = jb.GetStats();
  assert(stats.adaptive_target == RemoteAudioJitterBuffer::kMaxAdaptiveTarget);
  assert(stats.target_buffered <= RemoteAudioJitterBuffer::kMaxAdaptiveTarget);
  std::cout << "[PASS] TestAdaptiveTargetClamp (adaptive="
            << stats.adaptive_target << ", target=" << stats.target_buffered
            << ")\n";
}

// NotifyProducerGap(0) でも減衰し、バーストが続く間はバースト長に張り付くこと。
void TestAdaptiveTargetDecayOnZero() {
  RemoteAudioJitterBuffer jb;
  std::vector<int16_t> in_frame(480);
  std::vector<float> out_frame(480);
  uint64_t phase = 0;

  jb.NotifyProducerGap(RemoteAudioJitterBuffer::kMaxAdaptiveTarget);
  for (int i = 0; i < 45; ++i) {
    FillSine(in_frame, phase);
    assert(jb.Push(in_frame.data(), in_frame.size()));
  }
  std::fill(out_frame.begin(), out_frame.end(), 0.0f);
  jb.MixInto(out_frame.data(), out_frame.size(), 1.0f);
  assert(jb.GetStats().target_buffered ==
         RemoteAudioJitterBuffer::kMaxAdaptiveTarget);

  // 0 通知を 0.25ms 刻みで 1700 回（=425ms 分の減衰機会）。
  for (int i = 0; i < 1700; ++i) {
    jb.NotifyProducerGap(0);
    std::fill(out_frame.begin(), out_frame.end(), 0.0f);
    jb.MixInto(out_frame.data(), out_frame.size(), 1.0f);
  }
  auto stats = jb.GetStats();
  assert(stats.target_buffered ==
         RemoteAudioJitterBuffer::kDefaultTargetBufferedSamples);
  assert(stats.adaptive_target == 1440);  // 0 + 30ms の余裕のみ

  // 実運用と同じ順序（120ms gap 通知の直後に 0 通知が 11 回続く）でも、
  // 減衰は 2.75ms に収まり 147ms 付近を維持すること。
  for (int cycle = 0; cycle < 10; ++cycle) {
    jb.NotifyProducerGap(5760);
    for (int i = 0; i < 11; ++i) {
      jb.NotifyProducerGap(0);
    }
    std::fill(out_frame.begin(), out_frame.end(), 0.0f);
    jb.MixInto(out_frame.data(), out_frame.size(), 1.0f);
    stats = jb.GetStats();
    const size_t expected = 5760 - 11 * RemoteAudioJitterBuffer::kProducerGapDecay + 1440;
    assert(stats.adaptive_target == expected);
    assert(stats.target_buffered == expected);
  }
  std::cout << "[PASS] TestAdaptiveTargetDecayOnZero (decayed then pinned)\n";
}

// ResetProducerGap() で適応値が捨てられ、設定下限に戻ること（ミュート解除相当）。
void TestResetProducerGap() {
  RemoteAudioJitterBuffer jb;
  jb.NotifyProducerGap(RemoteAudioJitterBuffer::kMaxAdaptiveTarget);

  std::vector<int16_t> in_frame(480);
  std::vector<float> out_frame(480);
  uint64_t phase = 0;
  for (int i = 0; i < 45; ++i) {
    FillSine(in_frame, phase);
    assert(jb.Push(in_frame.data(), in_frame.size()));
  }
  std::fill(out_frame.begin(), out_frame.end(), 0.0f);
  jb.MixInto(out_frame.data(), out_frame.size(), 1.0f);
  assert(jb.GetStats().target_buffered ==
         RemoteAudioJitterBuffer::kMaxAdaptiveTarget);

  jb.ResetProducerGap();
  std::fill(out_frame.begin(), out_frame.end(), 0.0f);
  jb.MixInto(out_frame.data(), out_frame.size(), 1.0f);
  const auto stats = jb.GetStats();
  assert(stats.target_buffered ==
         RemoteAudioJitterBuffer::kDefaultTargetBufferedSamples);
  assert(stats.adaptive_target == 1440);  // 0 + 30ms
  std::cout << "[PASS] TestResetProducerGap (target=" << stats.target_buffered
            << ", adaptive=" << stats.adaptive_target << ")\n";
}

// 初回バースト（gap 未観測）が 120ms を超えても hard drop せず、
// 続くバースト待ち区間もアンダーランしないこと。
void TestInitialLargeBurstDoesNotHardDrop() {
  RemoteAudioJitterBuffer jb;
  std::vector<int16_t> in_frame(480);
  std::vector<float> out_frame(480);
  uint64_t phase = 0;

  // 初回 160ms バースト（16 フレーム）を gap 未観測のまま Push。
  for (int i = 0; i < 16; ++i) {
    FillSine(in_frame, phase);
    assert(jb.Push(in_frame.data(), in_frame.size()));
    if (i > 0) {
      jb.NotifyProducerGap(0);
    }
  }
  // 160ms 消費しても hard drop / underrun ともに 0。
  for (int i = 0; i < 16; ++i) {
    std::fill(out_frame.begin(), out_frame.end(), 0.0f);
    jb.MixInto(out_frame.data(), out_frame.size(), 1.0f);
  }
  const auto stats = jb.GetStats();
  assert(stats.hard_drop_count == 0);
  assert(stats.underrun_count == 0);
  assert(stats.target_buffered >= 7680);
  std::cout << "[PASS] TestInitialLargeBurstDoesNotHardDrop (target="
            << stats.target_buffered << ")\n";
}

// producer が B ms ごとに 10ms フレームを連続して送る定常バースト
// （実運用の OnData と同じく初回バーストは gap 未観測、2 回目以降は先頭のみ
// gap=B、残りは gap=0）で、アンダーランもハードドロップも起きないこと。
void RunSteadyProducerBurstTest(int burst_ms, const char* label) {
  RemoteAudioJitterBuffer jb;
  std::vector<float> out_frame(480);
  const size_t burst_samples =
      static_cast<size_t>(burst_ms) * 48;  // B ms 分の samples
  std::vector<int16_t> frame_buf(480);
  uint64_t phase = 0;

  const double burst_s = static_cast<double>(burst_ms) / 1000.0;
  const double cons_step = 480.0 / kSampleRate;

  double prod_time = 0.0;
  double cons_time = 0.0;
  bool first_burst = true;
  uint64_t warmup_underruns = 0;
  bool warmup_recorded = false;
  while (cons_time < 60.0) {
    if (!warmup_recorded && cons_time >= burst_s * 2.0) {
      warmup_underruns = jb.GetStats().underrun_count;
      warmup_recorded = true;
    }
    if (prod_time <= cons_time) {
      size_t remaining = burst_samples;
      bool first_frame_in_burst = true;
      while (remaining > 0) {
        const size_t n = (std::min)(remaining, frame_buf.size());
        frame_buf.resize(n);
        FillSine(frame_buf, phase);
        if (first_frame_in_burst) {
          if (!first_burst) {
            jb.NotifyProducerGap(burst_samples);
          }
          first_frame_in_burst = false;
        } else {
          jb.NotifyProducerGap(0);
        }
        assert(jb.Push(frame_buf.data(), frame_buf.size()));
        remaining -= n;
      }
      frame_buf.resize(480);
      first_burst = false;
      prod_time += burst_s;
    } else {
      std::fill(out_frame.begin(), out_frame.end(), 0.0f);
      jb.MixInto(out_frame.data(), out_frame.size(), 1.0f);
      cons_time += cons_step;
    }
  }

  const auto stats = jb.GetStats();
  // 初回バースト（gap 学習前）の遷移を除き、適応後は 60 秒間アンダーラン 0。
  assert(warmup_underruns <= 1);
  assert(stats.underrun_count == warmup_underruns);
  assert(stats.hard_drop_count == 0);
  assert(stats.overflow_drop_count == 0);
  std::cout << "[PASS] RunSteadyProducerBurstTest(" << label
            << ") target=" << stats.target_buffered
            << " avail=" << stats.available_samples
            << " warmup_underruns=" << warmup_underruns << "\n";
}

}  // namespace

int main() {
  TestPipeWireQuantum1024Continuous();
  TestVariableCallbackSizes();
  TestClockDriftCompensation(+0.005, "+0.5% consumer faster");
  TestClockDriftCompensation(-0.005, "-0.5% consumer slower");
  TestBurstOverflowCrossfadeRecovery();
  TestFlushAndFadeIn();
  TestDefaultTargetBufferedIs40ms();
  // 200ms 設定では 150ms の producer 停止を吸収できる。
  RunProducerStopTest(RemoteAudioJitterBuffer::kMaxTargetBufferedSamples, false,
                      "Test200msTargetAbsorbs150msProducerStop");
  // 既定 40ms では同じ 150ms 停止でアンダーランする（A/B の対照）。
  RunProducerStopTest(RemoteAudioJitterBuffer::kDefaultTargetBufferedSamples,
                      true, "Test40msTargetUnderrunsOn150msProducerStop");
  TestTargetBufferedClamp();
  TestTargetChangeWhilePrimed();
  TestAdaptiveTargetFollowsProducerBursts();
  TestUnderrunDoesNotDeprime();
  TestAdaptiveTargetIsAdaptivePortion();
  TestAdaptiveTargetClamp();
  TestAdaptiveTargetDecayOnZero();
  TestResetProducerGap();
  TestInitialLargeBurstDoesNotHardDrop();
  RunSteadyProducerBurstTest(120, "120ms bursts");
  RunSteadyProducerBurstTest(160, "160ms bursts");
  RunSteadyProducerBurstTest(227, "227ms bursts");
  RunSteadyProducerBurstTest(350, "350ms bursts");
  std::cout << "All RemoteAudioJitterBuffer tests passed.\n";
  return 0;
}
