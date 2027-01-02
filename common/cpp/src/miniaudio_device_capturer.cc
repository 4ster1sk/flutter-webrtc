#if defined(HAVE_MV_RNNOISE)

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>

#include "miniaudio_device_capturer.h"

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#elif defined(_MSC_VER)
#pragma warning(push, 0)
#endif
#define MA_NO_DECODING
#define MA_NO_ENCODING
#define MA_NO_GENERATION
#define MA_NO_ENGINE
#define MA_NO_NODE_GRAPH
#define MA_NO_RESOURCE_MANAGER
#include "miniaudio.h"
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#elif defined(_MSC_VER)
#pragma warning(pop)
#endif

#if defined(_WIN32)
#include <windows.h>
#endif

namespace flutter_webrtc_plugin {

namespace {

constexpr int kBitsPerSample = 16;
constexpr int kSampleRate = 48000;
constexpr size_t kChannelsDefault = 2;
constexpr size_t kFramesPer10ms = 480;
constexpr size_t kMaxSamplesPer10ms = kFramesPer10ms * kChannelsDefault;  // 960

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

class MiniaudioDeviceCapturer final : public CustomAudioDeviceCapturer {
 public:
  MiniaudioDeviceCapturer(std::string device_id, int channels)
      : device_id_(std::move(device_id)),
        channels_(channels == 1 ? 1 : kChannelsDefault) {}
  ~MiniaudioDeviceCapturer() override { Stop(); }

  MiniaudioDeviceCapturer(const MiniaudioDeviceCapturer&) = delete;
  MiniaudioDeviceCapturer& operator=(const MiniaudioDeviceCapturer&) = delete;

  bool Start(scoped_refptr<RTCAudioSource> source) override;
  void Stop() override;

 private:
  static void DataCallback(ma_device* device, void* output, const void* input,
                           ma_uint32 frame_count);
  void OnAudioFrames(const int16_t* samples, size_t count);

  std::string device_id_;
  size_t channels_;
  scoped_refptr<RTCAudioSource> source_;

  ma_context context_{};
  bool context_initialized_ = false;
  ma_device device_{};
  bool device_initialized_ = false;

  std::atomic<bool> running_{false};
  // 10ms（480 フレーム × 最大 2ch = 960 サンプル）未満の端数のみ保持する
  // 固定長バッファ（コールバック内ゼロアロケーション）。
  std::array<int16_t, kMaxSamplesPer10ms> tail_{};
  size_t tail_len_ = 0;
  std::array<int16_t, kMaxSamplesPer10ms> frame_{};
};

bool MiniaudioDeviceCapturer::Start(scoped_refptr<RTCAudioSource> source) {
  if (running_.load(std::memory_order_acquire)) return true;

  ma_result res = ma_context_init(nullptr, 0, nullptr, &context_);
  if (res != MA_SUCCESS) {
    std::cerr << "[DeviceCapturer] ma_context_init failed: "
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
      std::cerr << "[DeviceCapturer] Capture device '" << device_id_
                << "' not found via miniaudio ("
                << ma_get_backend_name(context_.backend) << ").\n";
      Stop();
      return false;
    }
  }

  ma_device_config config = ma_device_config_init(ma_device_type_capture);
  config.capture.format = ma_format_s16;
  config.capture.channels = static_cast<ma_uint32>(channels_);
  if (has_matched_id) {
    config.capture.pDeviceID = &matched_id;
  }
  config.sampleRate = static_cast<ma_uint32>(kSampleRate);
  config.periodSizeInFrames = static_cast<ma_uint32>(kFramesPer10ms);
  config.dataCallback = &MiniaudioDeviceCapturer::DataCallback;
  config.pUserData = this;

  tail_len_ = 0;
  source_ = source;
  running_.store(true, std::memory_order_release);

  res = ma_device_init(&context_, &config, &device_);
  if (res != MA_SUCCESS) {
    std::cerr << "[DeviceCapturer] ma_device_init failed ("
              << ma_get_backend_name(context_.backend)
              << "): " << ma_result_description(res) << "\n";
    Stop();
    return false;
  }
  device_initialized_ = true;

  res = ma_device_start(&device_);
  if (res != MA_SUCCESS) {
    std::cerr << "[DeviceCapturer] ma_device_start failed: "
              << ma_result_description(res) << "\n";
    Stop();
    return false;
  }
  return true;
}

void MiniaudioDeviceCapturer::Stop() {
  running_.store(false, std::memory_order_release);

  if (device_initialized_) {
    ma_device_uninit(&device_);
    device_initialized_ = false;
  }
  if (context_initialized_) {
    ma_context_uninit(&context_);
    context_initialized_ = false;
  }
  tail_len_ = 0;
  source_ = nullptr;
}

void MiniaudioDeviceCapturer::DataCallback(ma_device* device, void*,
                                           const void* input,
                                           ma_uint32 frame_count) {
  auto* self = static_cast<MiniaudioDeviceCapturer*>(device->pUserData);
  if (!self || !self->running_.load(std::memory_order_acquire) ||
      input == nullptr || frame_count == 0) {
    return;
  }
  self->OnAudioFrames(static_cast<const int16_t*>(input),
                      static_cast<size_t>(frame_count) * self->channels_);
}

void MiniaudioDeviceCapturer::OnAudioFrames(const int16_t* samples,
                                            size_t count) {
  const size_t samples_per_frame = kFramesPer10ms * channels_;
  size_t pos = 0;

  // 1. 前回残った端数（< 480 フレーム）を埋めて 1 フレーム送出する。
  if (tail_len_ > 0) {
    const size_t need = samples_per_frame - tail_len_;
    const size_t take = (std::min)(need, count);
    std::memcpy(tail_.data() + tail_len_, samples, take * sizeof(int16_t));
    tail_len_ += take;
    pos += take;
    if (tail_len_ == samples_per_frame) {
      if (!running_.load(std::memory_order_acquire)) return;
      if (source_) {
        source_->CaptureFrame(tail_.data(), kBitsPerSample, kSampleRate,
                              channels_, kFramesPer10ms);
      }
      tail_len_ = 0;
    }
  }

  // 2. 入力バッファから 480 フレーム単位で直接送出（ヒープ確保なし）。
  while (count - pos >= samples_per_frame) {
    if (!running_.load(std::memory_order_acquire)) return;
    std::memcpy(frame_.data(), samples + pos,
                samples_per_frame * sizeof(int16_t));
    pos += samples_per_frame;
    if (source_) {
      source_->CaptureFrame(frame_.data(), kBitsPerSample, kSampleRate,
                            channels_, kFramesPer10ms);
    }
  }

  // 3. 480 フレーム未満の端数を固定長バッファへ退避する。
  const size_t rem = count - pos;
  if (rem > 0) {
    std::memcpy(tail_.data(), samples + pos, rem * sizeof(int16_t));
    tail_len_ = rem;
  }
}

}  // namespace

std::unique_ptr<CustomAudioDeviceCapturer> CreateCustomAudioDeviceCapturer(
    const std::string& device_id, int channels) {
  return std::make_unique<MiniaudioDeviceCapturer>(device_id, channels);
}

}  // namespace flutter_webrtc_plugin

#endif  // HAVE_MV_RNNOISE
