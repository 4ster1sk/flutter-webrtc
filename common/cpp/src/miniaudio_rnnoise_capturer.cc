#if defined(HAVE_MV_RNNOISE)

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#endif
#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio_rnnoise_capturer.h"
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>

namespace flutter_webrtc_plugin {

namespace {

constexpr int kBitsPerSample = 16;
constexpr int kSampleRate = MV_RNNOISE_SAMPLE_RATE;       // 48000
constexpr size_t kChannels = 1;                           // mono
constexpr size_t kFramesPer10ms = MV_RNNOISE_FRAME_SIZE;  // 480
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

}  // namespace

float MiniaudioRnnoiseCapturer::GainDbToLinear(double gain_db) {
  if (std::isnan(gain_db)) return 1.0f;
  const double clamped = std::max(kMinGainDb, std::min(kMaxGainDb, gain_db));
  return static_cast<float>(std::pow(10.0, clamped / 20.0));
}

MiniaudioRnnoiseCapturer::MiniaudioRnnoiseCapturer(std::string device_id,
                                                   bool enable_rnnoise,
                                                   double gain_db)
    : device_id_(std::move(device_id)),
      enable_rnnoise_(enable_rnnoise),
      gain_linear_(GainDbToLinear(gain_db)) {}

MiniaudioRnnoiseCapturer::~MiniaudioRnnoiseCapturer() { Stop(); }

void MiniaudioRnnoiseCapturer::SetGainDb(double gain_db) {
  gain_linear_.store(GainDbToLinear(gain_db), std::memory_order_relaxed);
}

bool MiniaudioRnnoiseCapturer::Start(scoped_refptr<RTCAudioSource> source) {
  if (running_.load(std::memory_order_acquire)) return true;

  if (enable_rnnoise_) {
    rnnoise_ = mv_rnnoise_create();
    if (!rnnoise_) {
      std::cerr << "[RnnoiseCapturer] mv_rnnoise_create failed.\n";
      return false;
    }
  }

  ma_result res = ma_context_init(nullptr, 0, nullptr, &context_);
  if (res != MA_SUCCESS) {
    std::cerr << "[RnnoiseCapturer] ma_context_init failed: "
              << ma_result_description(res) << "\n";
    Stop();
    return false;
  }
  context_initialized_ = true;

  ma_device_id matched_id{};
  bool has_matched_id = false;
  if (!device_id_.empty() && device_id_ != "default") {
    ma_device_info* capture_infos = nullptr;
    ma_uint32 capture_count = 0;
    if (ma_context_get_devices(&context_, nullptr, nullptr, &capture_infos,
                               &capture_count) == MA_SUCCESS) {
      // 1st pass: exact name match.
      for (ma_uint32 i = 0; i < capture_count; ++i) {
        const std::string name = capture_infos[i].name;
        if (name == device_id_) {
          matched_id = capture_infos[i].id;
          has_matched_id = true;
          break;
        }
      }
      // 2nd pass: substring match for backend label formatting differences.
      if (!has_matched_id) {
        for (ma_uint32 i = 0; i < capture_count; ++i) {
          const std::string name = capture_infos[i].name;
          if (!name.empty() &&
              (name.find(device_id_) != std::string::npos ||
               device_id_.find(name) != std::string::npos)) {
            matched_id = capture_infos[i].id;
            has_matched_id = true;
            break;
          }
        }
      }
    }
    if (!has_matched_id) {
      std::cerr << "[RnnoiseCapturer] Capture device '" << device_id_
                << "' not found via miniaudio ("
                << ma_get_backend_name(context_.backend)
                << "); falling back to default device.\n";
    }
  }

  ma_device_config config = ma_device_config_init(ma_device_type_capture);
  config.capture.format = ma_format_s16;
  config.capture.channels = static_cast<ma_uint32>(kChannels);
  if (has_matched_id) {
    config.capture.pDeviceID = &matched_id;
  }
  config.sampleRate = static_cast<ma_uint32>(kSampleRate);
  config.periodSizeInFrames = static_cast<ma_uint32>(kFramesPer10ms);
  config.dataCallback = &MiniaudioRnnoiseCapturer::DataCallback;
  config.pUserData = this;

  pending_.clear();
  pending_.reserve(kFramesPer10ms * 8);
  source_ = source;
  running_.store(true, std::memory_order_release);

  res = ma_device_init(&context_, &config, &device_);
  if (res != MA_SUCCESS) {
    std::cerr << "[RnnoiseCapturer] ma_device_init failed ("
              << ma_get_backend_name(context_.backend)
              << "): " << ma_result_description(res) << "\n";
    Stop();
    return false;
  }
  device_initialized_ = true;

  res = ma_device_start(&device_);
  if (res != MA_SUCCESS) {
    std::cerr << "[RnnoiseCapturer] ma_device_start failed: "
              << ma_result_description(res) << "\n";
    Stop();
    return false;
  }
  return true;
}

void MiniaudioRnnoiseCapturer::Stop() {
  running_.store(false, std::memory_order_release);

  if (device_initialized_) {
    ma_device_uninit(&device_);
    device_initialized_ = false;
  }
  if (context_initialized_) {
    ma_context_uninit(&context_);
    context_initialized_ = false;
  }
  if (rnnoise_) {
    mv_rnnoise_destroy(rnnoise_);
    rnnoise_ = nullptr;
  }
  pending_.clear();
  source_ = nullptr;
}

void MiniaudioRnnoiseCapturer::DataCallback(ma_device* device, void*,
                                            const void* input,
                                            ma_uint32 frame_count) {
  auto* self = static_cast<MiniaudioRnnoiseCapturer*>(device->pUserData);
  if (!self || !self->running_.load(std::memory_order_acquire) ||
      input == nullptr || frame_count == 0) {
    return;
  }
  self->OnAudioFrames(static_cast<const int16_t*>(input),
                      static_cast<size_t>(frame_count));
}

void MiniaudioRnnoiseCapturer::OnAudioFrames(const int16_t* samples,
                                             size_t count) {
  pending_.insert(pending_.end(), samples, samples + count);

  size_t offset = 0;
  const float gain = gain_linear_.load(std::memory_order_relaxed);
  const bool apply_gain = std::fabs(gain - 1.0f) > 1e-4f;

  while (pending_.size() - offset >= kFramesPer10ms) {
    if (!running_.load(std::memory_order_acquire)) break;

    std::memcpy(frame_.data(), pending_.data() + offset,
                kFramesPer10ms * sizeof(int16_t));
    offset += kFramesPer10ms;

    if (rnnoise_) {
      mv_rnnoise_process_i16(rnnoise_, frame_.data(), kFramesPer10ms);
    }

    if (apply_gain) {
      for (int16_t& sample : frame_) {
        const float norm = static_cast<float>(sample) / 32768.0f;
        const float limited = ApplySoftLimiter(norm * gain);
        const float scaled = std::round(limited * 32767.0f);
        sample = static_cast<int16_t>(
            std::max(-32768.0f, std::min(32767.0f, scaled)));
      }
    }

    if (source_) {
      source_->CaptureFrame(frame_.data(), kBitsPerSample, kSampleRate,
                            kChannels, kFramesPer10ms);
    }
  }

  if (offset > 0) {
    const size_t remaining = pending_.size() - offset;
    if (remaining > 0) {
      std::memmove(pending_.data(), pending_.data() + offset,
                   remaining * sizeof(int16_t));
    }
    pending_.resize(remaining);
  }
}

std::unique_ptr<RnnoiseMicCapturer> CreateRnnoiseMicCapturer(
    const std::string& device_id, bool enable_rnnoise, double gain_db) {
  return std::make_unique<MiniaudioRnnoiseCapturer>(device_id, enable_rnnoise,
                                                    gain_db);
}

}  // namespace flutter_webrtc_plugin

#endif  // HAVE_MV_RNNOISE
