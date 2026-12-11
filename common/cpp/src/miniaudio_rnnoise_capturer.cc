#if defined(HAVE_MV_RNNOISE)

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#elif defined(_MSC_VER)
#pragma warning(push, 0)
#endif
#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio_rnnoise_capturer.h"
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#elif defined(_MSC_VER)
#pragma warning(pop)
#endif

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>

#if defined(_WIN32)
#include <windows.h>
#endif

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

std::string NativeDeviceIdString(ma_backend backend, const ma_device_id& id) {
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

float MiniaudioRnnoiseCapturer::GainDbToLinear(double gain_db) {
  if (std::isnan(gain_db)) return 1.0f;
  const double clamped = (std::max)(kMinGainDb, (std::min)(kMaxGainDb, gain_db));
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
      // 1st pass: exact match against backend native device ID (Pulse/ALSA/WASAPI).
      for (ma_uint32 i = 0; i < capture_count; ++i) {
        const std::string native_id =
            NativeDeviceIdString(context_.backend, capture_infos[i].id);
        if (!native_id.empty() && native_id == device_id_) {
          matched_id = capture_infos[i].id;
          has_matched_id = true;
          break;
        }
      }
      // 2nd pass: exact match against human-readable device name.
      if (!has_matched_id) {
        for (ma_uint32 i = 0; i < capture_count; ++i) {
          if (std::string(capture_infos[i].name) == device_id_) {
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

  tail_len_ = 0;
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
  tail_len_ = 0;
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

void MiniaudioRnnoiseCapturer::ProcessAndEmitFrame(int16_t* pcm, float gain,
                                                   bool apply_gain) {
  // DSP 順序: RNNoise で定常ノイズを除去してから入力ゲイン＋ソフトリミッターを適用する
  // （ゲイン先行による背景ノイズ増幅を防ぐため）。
  if (rnnoise_) {
    mv_rnnoise_process_i16(rnnoise_, pcm, kFramesPer10ms);
  }

  if (apply_gain) {
    for (size_t i = 0; i < kFramesPer10ms; ++i) {
      const float norm = static_cast<float>(pcm[i]) / 32768.0f;
      const float limited = ApplySoftLimiter(norm * gain);
      const float scaled = std::round(limited * 32767.0f);
      pcm[i] = static_cast<int16_t>(
          (std::max)(-32768.0f, (std::min)(32767.0f, scaled)));
    }
  }

  if (source_) {
    source_->CaptureFrame(pcm, kBitsPerSample, kSampleRate, kChannels,
                          kFramesPer10ms);
  }
}

void MiniaudioRnnoiseCapturer::OnAudioFrames(const int16_t* samples,
                                             size_t count) {
  const float gain = gain_linear_.load(std::memory_order_relaxed);
  const bool apply_gain = std::fabs(gain - 1.0f) > 1e-4f;
  size_t pos = 0;

  // 1. 前回残った端数（< 480 サンプル）を埋めて 1 フレーム処理する。
  if (tail_len_ > 0) {
    const size_t need = kFramesPer10ms - tail_len_;
    const size_t take = (std::min)(need, count);
    std::memcpy(tail_.data() + tail_len_, samples, take * sizeof(int16_t));
    tail_len_ += take;
    pos += take;
    if (tail_len_ == kFramesPer10ms) {
      if (!running_.load(std::memory_order_acquire)) return;
      ProcessAndEmitFrame(tail_.data(), gain, apply_gain);
      tail_len_ = 0;
    }
  }

  // 2. 入力バッファから 480 サンプル単位で直接処理（ヒープ確保なし）。
  while (count - pos >= kFramesPer10ms) {
    if (!running_.load(std::memory_order_acquire)) return;
    std::memcpy(frame_.data(), samples + pos, kFramesPer10ms * sizeof(int16_t));
    pos += kFramesPer10ms;
    ProcessAndEmitFrame(frame_.data(), gain, apply_gain);
  }

  // 3. 480 サンプル未満の端数を固定長バッファへ退避する。
  const size_t rem = count - pos;
  if (rem > 0) {
    std::memcpy(tail_.data(), samples + pos, rem * sizeof(int16_t));
    tail_len_ = rem;
  }
}

std::unique_ptr<RnnoiseMicCapturer> CreateRnnoiseMicCapturer(
    const std::string& device_id, bool enable_rnnoise, double gain_db) {
  return std::make_unique<MiniaudioRnnoiseCapturer>(device_id, enable_rnnoise,
                                                    gain_db);
}

}  // namespace flutter_webrtc_plugin

#endif  // HAVE_MV_RNNOISE
