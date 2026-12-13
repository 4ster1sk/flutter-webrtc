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
  // At most 1 initial re-prime when jumping from 480 -> 1920, never repeated underruns.
  assert(stats.underrun_count <= 1);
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
    assert(stats.underrun_count > 0);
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
  std::cout << "All RemoteAudioJitterBuffer tests passed.\n";
  return 0;
}
