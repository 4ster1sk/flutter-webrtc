#include "pulse_rnnoise_capturer.h"

#if defined(__linux__) && defined(HAVE_LIBPULSE) && defined(HAVE_MV_RNNOISE)

#include <pulse/context.h>
#include <pulse/error.h>
#include <pulse/introspect.h>
#include <pulse/mainloop.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <vector>

namespace flutter_webrtc_plugin {

namespace {

constexpr int kBitsPerSample = 16;
constexpr int kSampleRate = MV_RNNOISE_SAMPLE_RATE;       // 48000
constexpr size_t kChannels = 1;                           // mono
constexpr size_t kFramesPer10ms = MV_RNNOISE_FRAME_SIZE;  // 480
constexpr size_t kFrameBytes = kFramesPer10ms * kChannels * sizeof(int16_t);
constexpr double kMinGainDb = -24.0;
constexpr double kMaxGainDb = 24.0;
constexpr float kLimiterKnee = 0.95f;

inline float ApplySoftLimiter(float v) {
  const float abs_v = std::fabs(v);
  if (abs_v <= kLimiterKnee) return v;
  const float headroom = 1.0f - kLimiterKnee;
  const float compressed =
      kLimiterKnee + headroom * std::tanh((abs_v - kLimiterKnee) / headroom);
  return v >= 0.0f ? compressed : -compressed;
}

struct SourceLookup {
  pa_mainloop* ml = nullptr;
  std::string wanted;
  std::string matched_name;
  bool done = false;
};

void OnSourceInfo(pa_context*, const pa_source_info* info, int eol,
                  void* userdata) {
  auto* ctx = static_cast<SourceLookup*>(userdata);
  if (eol != 0 || info == nullptr) {
    ctx->done = true;
    pa_mainloop_quit(ctx->ml, 0);
    return;
  }
  if (!ctx->matched_name.empty()) return;
  const std::string name = info->name ? info->name : "";
  const std::string desc = info->description ? info->description : "";
  if (name == ctx->wanted || desc == ctx->wanted) {
    ctx->matched_name = name;
  }
}

void OnContextState(pa_context* c, void* userdata) {
  auto* ctx = static_cast<SourceLookup*>(userdata);
  const pa_context_state_t st = pa_context_get_state(c);
  if (st == PA_CONTEXT_READY) {
    pa_operation* op =
        pa_context_get_source_info_list(c, OnSourceInfo, userdata);
    if (op != nullptr) {
      pa_operation_unref(op);
    } else {
      ctx->done = true;
      pa_mainloop_quit(ctx->ml, 0);
    }
  } else if (st == PA_CONTEXT_FAILED || st == PA_CONTEXT_TERMINATED) {
    ctx->done = true;
    pa_mainloop_quit(ctx->ml, 0);
  }
}

}  // namespace

float PulseRnnoiseCapturer::GainDbToLinear(double gain_db) {
  if (std::isnan(gain_db)) return 1.0f;
  const double clamped = std::max(kMinGainDb, std::min(kMaxGainDb, gain_db));
  return static_cast<float>(std::pow(10.0, clamped / 20.0));
}

std::string PulseRnnoiseCapturer::ResolveSourceName(
    const std::string& device_id) {
  if (device_id.empty() || device_id == "default") {
    return std::string();
  }

  pa_mainloop* ml = pa_mainloop_new();
  if (!ml) return std::string();

  pa_mainloop_api* api = pa_mainloop_get_api(ml);
  pa_context* pa_ctx = pa_context_new(api, "matrix-voice-probe");
  if (!pa_ctx) {
    pa_mainloop_free(ml);
    return std::string();
  }

  SourceLookup lookup;
  lookup.ml = ml;
  lookup.wanted = device_id;

  pa_context_set_state_callback(pa_ctx, OnContextState, &lookup);
  if (pa_context_connect(pa_ctx, nullptr, PA_CONTEXT_NOFLAGS, nullptr) >= 0) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    while (!lookup.done && std::chrono::steady_clock::now() < deadline) {
      if (pa_mainloop_iterate(ml, 0, nullptr) < 0) break;
      if (!lookup.done) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      }
    }
    pa_context_set_state_callback(pa_ctx, nullptr, nullptr);
    pa_context_disconnect(pa_ctx);
  }

  pa_context_unref(pa_ctx);
  pa_mainloop_free(ml);
  if (lookup.matched_name.empty()) {
    std::cerr << "[RnnoiseCapturer] Source '" << device_id
              << "' not found; falling back to default source.\n";
  }
  return lookup.matched_name;
}

PulseRnnoiseCapturer::PulseRnnoiseCapturer(std::string device_id,
                                           bool enable_rnnoise, double gain_db)
    : device_id_(std::move(device_id)),
      enable_rnnoise_(enable_rnnoise),
      gain_linear_(GainDbToLinear(gain_db)) {}

PulseRnnoiseCapturer::~PulseRnnoiseCapturer() { Stop(); }

void PulseRnnoiseCapturer::SetGainDb(double gain_db) {
  gain_linear_.store(GainDbToLinear(gain_db), std::memory_order_relaxed);
}

bool PulseRnnoiseCapturer::Start(scoped_refptr<RTCAudioSource> source) {
  if (running_) return true;

  if (enable_rnnoise_) {
    rnnoise_ = mv_rnnoise_create();
    if (!rnnoise_) {
      std::cerr << "[RnnoiseCapturer] mv_rnnoise_create failed.\n";
      return false;
    }
  }

  const std::string resolved = ResolveSourceName(device_id_);
  const char* pa_dev = resolved.empty() ? nullptr : resolved.c_str();

  pa_sample_spec spec;
  spec.format = PA_SAMPLE_S16LE;
  spec.rate = kSampleRate;
  spec.channels = static_cast<uint8_t>(kChannels);

  pa_buffer_attr attr;
  attr.maxlength = static_cast<uint32_t>(-1);
  attr.tlength = static_cast<uint32_t>(-1);
  attr.prebuf = static_cast<uint32_t>(-1);
  attr.minreq = static_cast<uint32_t>(-1);
  attr.fragsize = static_cast<uint32_t>(kFrameBytes);

  int error = 0;
  const char* stream_name =
      enable_rnnoise_ ? "Microphone (RNNoise)" : "Microphone (Gain)";
  simple_ = pa_simple_new(nullptr, "matrix-voice", PA_STREAM_RECORD, pa_dev,
                          stream_name, &spec, nullptr, &attr, &error);
  if (!simple_) {
    std::cerr << "[RnnoiseCapturer] pa_simple_new failed (dev='"
              << (pa_dev ? pa_dev : "default")
              << "'): " << pa_strerror(error) << "\n";
    if (rnnoise_) {
      mv_rnnoise_destroy(rnnoise_);
      rnnoise_ = nullptr;
    }
    return false;
  }

  source_ = source;
  running_ = true;
  capture_thread_ = std::thread(&PulseRnnoiseCapturer::CaptureThread, this);
  return true;
}

void PulseRnnoiseCapturer::Stop() {
  if (!running_) {
    if (rnnoise_) {
      mv_rnnoise_destroy(rnnoise_);
      rnnoise_ = nullptr;
    }
    return;
  }
  running_ = false;

  if (capture_thread_.joinable()) {
    capture_thread_.join();
  }

  if (simple_) {
    pa_simple_free(simple_);
    simple_ = nullptr;
  }
  if (rnnoise_) {
    mv_rnnoise_destroy(rnnoise_);
    rnnoise_ = nullptr;
  }
  source_ = nullptr;
}

void PulseRnnoiseCapturer::CaptureThread() {
  std::vector<int16_t> buf(kFramesPer10ms * kChannels, int16_t{0});

  while (running_) {
    int error = 0;
    if (pa_simple_read(simple_, buf.data(), kFrameBytes, &error) < 0) {
      std::cerr << "[RnnoiseCapturer] pa_simple_read error: "
                << pa_strerror(error) << " -- stopping capture.\n";
      running_ = false;
      break;
    }
    if (!running_) break;

    if (rnnoise_) {
      mv_rnnoise_process_i16(rnnoise_, buf.data(), kFramesPer10ms);
    }

    const float gain = gain_linear_.load(std::memory_order_relaxed);
    if (std::fabs(gain - 1.0f) > 1e-4f) {
      for (int16_t& sample : buf) {
        const float norm = static_cast<float>(sample) / 32768.0f;
        const float limited = ApplySoftLimiter(norm * gain);
        const float scaled = std::round(limited * 32767.0f);
        sample = static_cast<int16_t>(
            std::max(-32768.0f, std::min(32767.0f, scaled)));
      }
    }

    if (source_) {
      source_->CaptureFrame(buf.data(), kBitsPerSample, kSampleRate, kChannels,
                            kFramesPer10ms);
    }
  }
}

std::unique_ptr<RnnoiseMicCapturer> CreateRnnoiseMicCapturer(
    const std::string& device_id, bool enable_rnnoise, double gain_db) {
  return std::make_unique<PulseRnnoiseCapturer>(device_id, enable_rnnoise,
                                                gain_db);
}

}  // namespace flutter_webrtc_plugin

#endif  // __linux__ && HAVE_LIBPULSE && HAVE_MV_RNNOISE
