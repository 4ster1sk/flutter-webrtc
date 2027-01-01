#if defined(_MSC_VER) && !defined(_CRT_SECURE_NO_WARNINGS)
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "flutter_encoded_relay.h"

#include "encoded_relay_policy.h"
#include "task_runner.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(FLUTTER_WEBRTC_ENCODED_RELAY)
#include "rtc_audio_source.h"
#include "rtc_audio_track.h"
#include "rtc_media_track.h"
#include "rtc_passthrough_audio.h"
#include "rtc_rtp_parameters.h"
#include "rtc_rtp_receiver.h"
#include "rtc_video_frame.h"
#include "rtc_video_source.h"
#include "rtc_video_track.h"
#if defined(FLUTTER_WEBRTC_HAS_PASSTHROUGH_TOGGLE)
#include "rtc_encoded_relay_control.h"
#endif
#endif

namespace flutter_webrtc_plugin {

namespace {

bool IsEncodedRelayMethodName(const std::string& name) {
  return name == "createEncodedRelay" || name == "encodedRelayGetStats" ||
         name == "encodedRelayRequestKeyFrame" ||
         name == "encodedRelaySetPreviewEnabled" ||
         name == "encodedRelaySetPassthroughEnabled" ||
         name == "disposeEncodedRelay";
}

// The remaining helpers are used only by the guarded implementation below.
// Keeping them unguarded would make the stub build (the option is off on
// embedded targets) fail -Werror's unused-function checks.
#if defined(FLUTTER_WEBRTC_ENCODED_RELAY)

constexpr char kEncodedRelaySourcePrefix[] = "whip-relay:";
constexpr char kEncodedRelayEventPrefix[] =
    "FlutterWebRTC/encodedRelayEvent";

std::string Lowercase(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return value;
}

bool WantsAudio(const EncodableMap& constraints) {
  auto audio_it = constraints.find(EncodableValue("audio"));
  if (audio_it == constraints.end()) {
    return false;
  }
  if (TypeIs<bool>(audio_it->second)) {
    return GetValue<bool>(audio_it->second);
  }
  return TypeIs<EncodableMap>(audio_it->second);
}

#endif  // FLUTTER_WEBRTC_ENCODED_RELAY

}  // namespace

#if defined(FLUTTER_WEBRTC_ENCODED_RELAY)

namespace {

struct RelayStats {
  int64_t frames = 0;
  int64_t key_frames = 0;
  int64_t dropped = 0;
  int64_t audio_packets = 0;
  int64_t audio_dropped = 0;
  int width = 0;
  int height = 0;
  std::string codec;
};

struct RelayDebugConfig {
  bool enabled = false;
  bool verbose = false;
};

std::string Trim(std::string value) {
  auto is_space = [](unsigned char c) { return std::isspace(c) != 0; };
  while (!value.empty() && is_space(static_cast<unsigned char>(value.front()))) {
    value.erase(value.begin());
  }
  while (!value.empty() && is_space(static_cast<unsigned char>(value.back()))) {
    value.pop_back();
  }
  return value;
}

RelayDebugConfig ReadRelayDebugConfig() {
  RelayDebugConfig config;
  const char* raw = std::getenv("FLUTTER_WEBRTC_RELAY_DEBUG");
  if (raw == nullptr || Trim(raw).empty()) {
    raw = std::getenv("SARDRY_WHIP_DEBUG");
  }
  if (raw == nullptr) {
    return config;
  }
  const std::string val = Lowercase(Trim(raw));
  if (val != "1" && val != "true" && val != "yes" && val != "verbose") {
    return config;
  }
  config.enabled = true;
  config.verbose = (val == "verbose");
  return config;
}

constexpr size_t kMaxQueuedVideoFrames = 120;
// Bound the memory held by queued encoded frames independently of the frame
// count: large key frames and high-bitrate streams can be much bigger than
// average deltas. 16 MiB covers several seconds at typical 1080p bitrates.
constexpr size_t kMaxQueuedVideoBytes = 16 * 1024 * 1024;

// Samples of one Opus frame at 48 kHz from the TOC configuration; 0 unknown.
int OpusFrameSamples(uint8_t config) {
  static constexpr int kSilk[4] = {480, 960, 1920, 2880};   // 10/20/40/60 ms
  static constexpr int kHybrid[2] = {480, 960};             // 10/20 ms
  static constexpr int kCelt[4] = {120, 240, 480, 960};     // 2.5/5/10/20 ms
  if (config < 12) {
    return kSilk[config & 3];
  }
  if (config < 16) {
    return kHybrid[config & 1];
  }
  return kCelt[config & 3];
}

// Duration of an Opus packet at 48 kHz, or 0 when it cannot be parsed.
int OpusPacketSamples(const uint8_t* data, size_t size) {
  if (data == nullptr || size == 0) {
    return 0;
  }
  const uint8_t toc = data[0];
  const int frame_samples = OpusFrameSamples(toc >> 3);
  if (frame_samples == 0) {
    return 0;
  }
  const uint8_t code = toc & 0x03;
  int frames = 1;
  if (code == 1 || code == 2) {
    frames = 2;
  } else if (code == 3) {
    if (size < 2) {
      return 0;
    }
    frames = data[1] & 0x3F;
    if (frames <= 0) {
      return 0;
    }
  }
  return frame_samples * frames;
}

struct PendingVideoFrame {
  scoped_refptr<RTCVideoFrame> frame;
  uint32_t rtp_timestamp;
  uint64_t generation;
  size_t bytes;
};

class RelaySink;

// libwebrtc.so calls this sink when the passthrough encoder needs a key
// frame. Only ref-counted interfaces may cross the library boundary: the
// plugin is built with the system libstdc++ while libwebrtc.so carries its
// own libc++, so a std::function built here would be destroyed and invoked
// with the wrong layout inside libwebrtc.so.
class RelayKeyFrameSink : public RTCKeyFrameRequestSink {
 public:
  explicit RelayKeyFrameSink(std::weak_ptr<RelaySink> sink)
      : sink_(std::move(sink)) {}

  void OnKeyFrameRequest() override;

 private:
  std::weak_ptr<RelaySink> sink_;
};

// State shared by the receiver callbacks and the platform-thread API. The
// callbacks can run on the network thread, so every field is guarded by the
// mutex. Stop() detaches the sources before the relay is freed; a callback that
// already copied a source reference is harmless because it checks `stopped_`
// again before pushing a frame.
class RelaySink : public std::enable_shared_from_this<RelaySink> {
 public:
  RelaySink(const std::string& relay_id,
            scoped_refptr<RTCVideoSource> video_source,
            scoped_refptr<RTCAudioSource> audio_source,
            std::shared_ptr<EventChannelProxy> event_channel,
            TaskRunner* task_runner,
            std::function<void()> key_frame_requester)
      : relay_id_(relay_id),
        video_source_(std::move(video_source)),
        audio_source_(std::move(audio_source)),
        event_channel_(std::move(event_channel)),
        task_runner_(task_runner),
        key_frame_requester_(std::move(key_frame_requester)),
        debug_config_(ReadRelayDebugConfig()),
        last_debug_summary_(std::chrono::steady_clock::now()) {
    video_thread_ = std::thread([this]() { VideoLoop(); });
    if (audio_source_.get()) {
      audio_thread_ = std::thread([this]() { AudioLoop(); });
    }
  }

  ~RelaySink() {
    Stop(false);
    if (audio_thread_.joinable()) {
      audio_thread_.join();
    }
    if (video_thread_.joinable()) {
      video_thread_.join();
    }
  }

  void OnEncodedVideoFrame(const uint8_t* data,
                           size_t size,
                           RTCEncodedVideoCodec codec,
                           bool is_key_frame,
                           int width,
                           int height,
                           uint32_t rtp_timestamp) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopped_) {
        return;
      }
      if (codec != RTCEncodedVideoCodec::kH264) {
        ++stats_.dropped;
        if (!logged_unsupported_codec_) {
          logged_unsupported_codec_ = true;
          std::cerr << "[encoded relay " << relay_id_
                    << "] dropping frames with an unsupported codec"
                    << std::endl;
        }
        return;
      }
      if (data == nullptr || size == 0) {
        ++stats_.dropped;
        return;
      }
      ++debug_in_cb_;
    }

    const uint8_t* frame_data = data;
    size_t frame_size = size;
    size_t fragments = 1;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      ++debug_tu_out_;
    }

    bool wait_for_stream_change = false;
    bool log_resolution_change = false;
    bool clear_dropping_after_frame = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopped_) {
        return;
      }
      // Wait for a key frame, otherwise the receiver would start the relay in
      // the middle of a GOP.
      if (!seen_key_frame_ && !is_key_frame) {
        ++stats_.dropped;
        return;
      }
      if ((width <= 0 || height <= 0) && !is_key_frame) {
        // Delta frames report 0x0; reuse the size of the last relayed frame,
        // otherwise CreateEncoded() drops every delta frame. A keyframe
        // reporting 0x0 keeps width/height 0 so CreateEncoded() parses its
        // SPS instead of reusing the previous stream's resolution.
        width = stats_.width;
        height = stats_.height;
      }
      if (relay_policy::ShouldWaitForKeyFrame(dropping_frames_, is_key_frame,
                                              width, height, stats_.width,
                                              stats_.height)) {
        dropping_frames_ = true;
        if (!logged_resolution_change_) {
          logged_resolution_change_ = true;
          log_resolution_change = true;
        }
        ++stats_.dropped;
        wait_for_stream_change = true;
      } else if (dropping_frames_ && is_key_frame) {
        // Clear only after CreateEncoded() succeeds, so a keyframe whose
        // resolution cannot be recovered keeps waiting for the next one.
        clear_dropping_after_frame = true;
      }
    }
    if (wait_for_stream_change) {
      if (log_resolution_change) {
        std::cerr << "[encoded relay " << relay_id_
                  << "] stream parameters changed, dropping frames until the "
                     "next key frame"
                  << std::endl;
      }
      MaybeLogDebugSummary(codec);
      return;
    }

    scoped_refptr<RTCVideoFrame> frame = RTCVideoFrame::CreateEncoded(
        frame_data, frame_size, codec, width, height, is_key_frame,
        RTCVideoFrame::kVideoRotation_0, rtp_timestamp);
    if (!frame.get()) {
      bool log_create_failed = false;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        ++stats_.dropped;
        if (!logged_create_failed_) {
          logged_create_failed_ = true;
          log_create_failed = true;
        }
        if (is_key_frame) {
          // Keep waiting for a keyframe with a recoverable resolution instead
          // of falling back to the previous stream's size.
          dropping_frames_ = true;
          logged_resolution_change_ = true;
        }
      }
      if (log_create_failed) {
        std::cerr << "[encoded relay " << relay_id_
                  << "] no resolution for an incoming frame, dropping frames "
                     "until the next key frame"
                  << std::endl;
      }
      return;
    }
    frame->SetKeyFrameRequestCallback(
        new RefCountedObject<RelayKeyFrameSink>(weak_from_this()));

    const int frame_width = frame->width();
    const int frame_height = frame->height();
    bool send_first_key_frame = false;
    bool send_resolution = false;
    bool queue_overflow = false;
    bool request_key_frame_after_overflow = false;
    uint64_t queue_overflow_count = 0;
    size_t dropped_queued = 0;
    uint64_t frame_seq = 0;
    uint32_t delta_ticks = 0;
    std::string codec_name;

    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopped_) {
        return;
      }
      if (clear_dropping_after_frame) {
        dropping_frames_ = false;
        logged_resolution_change_ = false;
      }
      if (!seen_key_frame_) {
        if (!is_key_frame) {
          ++stats_.dropped;
          return;
        }
        seen_key_frame_ = true;
        send_first_key_frame = true;
      }

      if (relay_policy::ShouldOverflowVideoQueue(
              video_frames_.size(), queued_video_bytes_, frame_size,
              kMaxQueuedVideoFrames, kMaxQueuedVideoBytes)) {
        queue_overflow = true;
        queue_overflow_count = ++queue_overflow_count_;
        dropped_queued = video_frames_.size();
        video_frames_.clear();
        queued_video_bytes_ = 0;
        ++video_generation_;
        stats_.dropped += static_cast<int64_t>(dropped_queued);
        if (!is_key_frame) {
          dropping_frames_ = true;
          logged_resolution_change_ = true;
          ++stats_.dropped;
          request_key_frame_after_overflow = true;
        }
      }

      if (!request_key_frame_after_overflow) {
        if (is_key_frame) {
          ++stats_.key_frames;
        }
        ++stats_.frames;
        frame_seq = static_cast<uint64_t>(stats_.frames);

        if (has_debug_last_rtp_) {
          delta_ticks = rtp_timestamp - debug_last_rtp_;
        }
        debug_last_rtp_ = rtp_timestamp;
        has_debug_last_rtp_ = true;

        codec_name = "h264";
        stats_.codec = codec_name;

        if (frame_width > 0 && frame_height > 0 &&
            (frame_width != stats_.width || frame_height != stats_.height)) {
          stats_.width = frame_width;
          stats_.height = frame_height;
          send_resolution = true;
        }
        video_frames_.push_back(PendingVideoFrame{frame, rtp_timestamp,
                                                  video_generation_,
                                                  frame_size});
        queued_video_bytes_ += frame_size;
        if (video_frames_.size() > debug_max_queue_) {
          debug_max_queue_ = video_frames_.size();
        }
      }
    }

    if (queue_overflow) {
      if (queue_overflow_count == 1 || (queue_overflow_count % 100 == 0) ||
          debug_config_.enabled) {
        std::cerr << "[encoded relay " << relay_id_
                  << "] video queue reached limit (frames="
                  << kMaxQueuedVideoFrames
                  << ", bytes=" << kMaxQueuedVideoBytes << "); dropped "
                  << dropped_queued << " queued frames and "
                  << (request_key_frame_after_overflow
                          ? "waiting for next key frame"
                          : "resuming from incoming key frame")
                  << " (overflow #" << queue_overflow_count << ")" << std::endl;
      }
      if (request_key_frame_after_overflow) {
        video_cv_.notify_all();
        RequestKeyFrame();
        MaybeLogDebugSummary(codec);
        return;
      }
    }

    video_cv_.notify_one();

    if (debug_config_.enabled &&
        (debug_config_.verbose || frame_seq <= 20)) {
      std::cerr << "[encoded relay " << relay_id_ << " frame] #" << frame_seq
                << " codec=" << codec_name << " rtp_ts=" << rtp_timestamp
                << " delta_ticks=" << delta_ticks << " size=" << frame_size
                << " key=" << (is_key_frame ? 1 : 0)
                << " fragments=" << fragments << " " << frame_width << "x"
                << frame_height << std::endl;
    }
    MaybeLogDebugSummary(codec);

    if (send_first_key_frame) {
      EncodableMap event;
      event[EncodableValue("event")] = EncodableValue("firstKeyFrame");
      event[EncodableValue("codec")] = EncodableValue(codec_name);
      PostEvent(EncodableValue(event));
    }
    if (send_resolution) {
      EncodableMap event;
      event[EncodableValue("event")] = EncodableValue("resolutionChanged");
      event[EncodableValue("width")] =
          EncodableValue(static_cast<int32_t>(frame_width));
      event[EncodableValue("height")] =
          EncodableValue(static_cast<int32_t>(frame_height));
      PostEvent(EncodableValue(event));
    }
  }

  void OnEncodedAudioFrame(const uint8_t* data,
                           size_t size,
                           const char* mime_type) {
    const std::string mime = mime_type != nullptr ? Lowercase(mime_type) : "";
    const int duration_samples = OpusPacketSamples(data, size);
    const size_t units = duration_samples > 0
                             ? static_cast<size_t>(duration_samples) /
                                   passthrough_audio::kCarrierSamplesPer10Ms
                             : 0;
    const size_t chunks = passthrough_audio::CarrierTotalFor(size);
    uint8_t sequence = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopped_ || audio_source_.get() == nullptr) {
        return;
      }
      if (mime != "audio/opus" || duration_samples <= 0) {
        ++stats_.audio_dropped;
        return;
      }
      if (units == 0 || units > 6 || chunks == 0 || chunks > units) {
        // The packet does not fit the carrier: 10 ms units have to match the
        // packet duration, and a unit holds at most kMaxPayloadSize bytes.
        ++stats_.audio_dropped;
        if (!logged_large_audio_packet_) {
          logged_large_audio_packet_ = true;
          std::cerr << "[encoded relay " << relay_id_ << "] dropping a "
                    << size << " byte Opus packet with " << duration_samples
                    << " samples; it does not fit the audio carrier"
                    << std::endl;
        }
        return;
      }
      sequence = static_cast<uint8_t>(audio_sequence_++);
    }

    std::deque<std::vector<int16_t>> carriers;
    for (size_t unit_index = 0; unit_index < units; ++unit_index) {
      std::vector<int16_t> unit(passthrough_audio::kCarrierSamplesPer10Ms, 0);
      if (unit_index < chunks) {
        const size_t offset = unit_index * passthrough_audio::kMaxPayloadSize;
        const size_t length =
            std::min(passthrough_audio::kMaxPayloadSize, size - offset);
        passthrough_audio::WriteCarrier(
            reinterpret_cast<uint8_t*>(unit.data()),
            passthrough_audio::kCarrierBytesPer10Ms, sequence,
            static_cast<uint8_t>(unit_index), static_cast<uint8_t>(chunks),
            data + offset, length);
      }
      carriers.push_back(std::move(unit));
    }

    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopped_) {
        return;
      }
      ++stats_.audio_packets;
      constexpr size_t kMaxQueuedUnits = 100;  // one second of audio
      while (audio_units_.size() + carriers.size() > kMaxQueuedUnits &&
             !audio_units_.empty()) {
        audio_units_.pop_front();
        ++stats_.audio_dropped;
      }
      if (audio_units_.size() + carriers.size() > kMaxQueuedUnits) {
        ++stats_.audio_dropped;
        return;
      }
      for (std::vector<int16_t>& unit : carriers) {
        audio_units_.push_back(std::move(unit));
      }
    }
    // Wake AudioLoop right away when it is idle instead of letting it sleep
    // until its next 10 ms tick. When carriers are already queued the loop
    // keeps waiting for the pacing deadline.
    audio_cv_.notify_one();
  }

  void WaitForKeyFrame() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      seen_key_frame_ = false;
      dropping_frames_ = false;
      logged_resolution_change_ = false;
      ++video_generation_;
      video_frames_.clear();
      queued_video_bytes_ = 0;
    }
    video_cv_.notify_all();
  }

  void RequestKeyFrame() {
    std::function<void()> requester;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopped_) {
        return;
      }
      requester = key_frame_requester_;
    }
    if (requester) {
      requester();
    }
  }

  void Stop(bool notify) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopped_) {
        return;
      }
      stopped_ = true;
      video_source_ = nullptr;
      audio_source_ = nullptr;
      key_frame_requester_ = nullptr;
      video_frames_.clear();
      queued_video_bytes_ = 0;
      ++video_generation_;
      audio_units_.clear();
    }
    audio_cv_.notify_all();
    video_cv_.notify_all();

    if (notify) {
      PostEvent("ended");
    }

    if (audio_thread_.joinable() &&
        audio_thread_.get_id() != std::this_thread::get_id()) {
      audio_thread_.join();
    }
    if (video_thread_.joinable() &&
        video_thread_.get_id() != std::this_thread::get_id()) {
      video_thread_.join();
    }

    std::lock_guard<std::mutex> lock(mutex_);
    event_channel_.reset();
    task_runner_ = nullptr;
  }

  RelayStats Snapshot() {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
  }

 private:
  void VideoLoop() {
    using Clock = std::chrono::steady_clock;
    Clock::time_point anchor_delivery;
    bool has_anchor = false;
    uint64_t cumulative_ticks = 0;
    uint32_t last_rtp = 0;
    uint64_t generation = 0;
    constexpr auto kMaxPacingLateness = std::chrono::milliseconds(5);

    while (true) {
      PendingVideoFrame pending{};
      uint64_t next_cumulative_ticks = 0;
      bool rebase_after_delivery = false;
      Clock::time_point target{};
      {
        std::unique_lock<std::mutex> lock(mutex_);
        while (true) {
          if (stopped_) {
            return;
          }
          if (video_generation_ != generation) {
            generation = video_generation_;
            has_anchor = false;
            cumulative_ticks = 0;
            last_rtp = 0;
          }
          if (video_frames_.empty()) {
            video_cv_.wait(lock, [this]() {
              return stopped_ || !video_frames_.empty();
            });
            continue;
          }
          PendingVideoFrame& next = video_frames_.front();
          if (next.generation != generation) {
            queued_video_bytes_ -= next.bytes;
            video_frames_.pop_front();
            continue;
          }
          if (has_anchor) {
            const uint32_t delta_ticks =
                relay_policy::FrameIntervalTicks(last_rtp, next.rtp_timestamp);
            if (delta_ticks == 0) {
              rebase_after_delivery = true;
            } else {
              const uint32_t paced_ticks =
                  relay_policy::PacedFrameIntervalTicks(delta_ticks,
                                                        video_frames_.size());
              next_cumulative_ticks = cumulative_ticks + paced_ticks;
              target = anchor_delivery +
                       std::chrono::microseconds(
                           relay_policy::RtpTicksToMicros(
                               next_cumulative_ticks));
              if (Clock::now() < target) {
                video_cv_.wait_until(lock, target, [this, generation]() {
                  return stopped_ || video_generation_ != generation;
                });
                continue;
              }
            }
          }
          pending = std::move(next);
          queued_video_bytes_ -= pending.bytes;
          video_frames_.pop_front();
          break;
        }
      }

      scoped_refptr<RTCVideoSource> source;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_ || pending.generation != video_generation_) {
          continue;
        }
        source = video_source_;
      }
      if (!source.get() || !pending.frame.get()) {
        continue;
      }
      const Clock::time_point delivery_time = Clock::now();
      source->OnCapturedFrame(pending.frame);
      if (!has_anchor || rebase_after_delivery) {
        anchor_delivery = delivery_time;
        cumulative_ticks = 0;
        last_rtp = pending.rtp_timestamp;
        has_anchor = true;
      } else {
        cumulative_ticks = next_cumulative_ticks;
        last_rtp = pending.rtp_timestamp;
        const auto lateness = delivery_time - target;
        if (lateness > kMaxPacingLateness) {
          // The thread woke late; shift the anchor so queued frames do not
          // catch up in a burst.
          anchor_delivery += lateness;
          debug_pacing_late_.fetch_add(1, std::memory_order_relaxed);
        }
      }
    }
  }

  void AudioLoop() {
    using Clock = std::chrono::steady_clock;
    auto next = Clock::now();
    while (true) {
      std::vector<int16_t> unit;
      scoped_refptr<RTCAudioSource> source;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        while (true) {
          if (stopped_) {
            return;
          }
          if (audio_units_.empty()) {
            // Idle: wait for a carrier (notified by OnEncodedAudioFrame)
            // instead of polling until the next 10 ms tick.
            audio_cv_.wait(lock, [this]() {
              return stopped_ || !audio_units_.empty();
            });
            if (stopped_) {
              return;
            }
            // Keep at least 10 ms spacing from the previous carrier. After a
            // true idle gap next is already in the past, so rebase it to now
            // and send immediately; otherwise the deadline stays in place.
            next = std::max(next, Clock::now());
          }
          const auto now = Clock::now();
          if (now >= next) {
            unit = std::move(audio_units_.front());
            audio_units_.pop_front();
            source = audio_source_;
            break;
          }
          // A carrier is queued but the previous one was sent less than
          // 10 ms ago: wait for the pacing deadline. Enqueue notifications
          // must not shorten the interval, so the predicate only checks stop.
          audio_cv_.wait_until(lock, next,
                               [this]() { return stopped_; });
        }
      }

      if (!unit.empty() && source.get()) {
        source->CaptureFrame(
            unit.data(), 16,
            static_cast<int>(passthrough_audio::kCarrierSampleRateHz), 1,
            passthrough_audio::kCarrierSamplesPer10Ms);
      }
      // Push at most one carrier per 10 ms. Idle ticks do not call
      // CaptureFrame, so the send stream keeps its timestamps and the next
      // packet resumes where the relay stopped instead of compressing the
      // timeline.
      next += std::chrono::milliseconds(10);
      const auto now = Clock::now();
      if (now > next + std::chrono::milliseconds(200)) {
        next = now;
      }
    }
  }

  void MaybeLogDebugSummary(RTCEncodedVideoCodec codec) {
    if (!debug_config_.enabled) {
      return;
    }
    (void)codec;
    const auto now = std::chrono::steady_clock::now();
    uint64_t in_cb = 0;
    uint64_t tu_out = 0;
    size_t queue_size = 0;
    size_t max_queue = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (now - last_debug_summary_ < std::chrono::seconds(2)) {
        return;
      }
      last_debug_summary_ = now;
      in_cb = debug_in_cb_;
      tu_out = debug_tu_out_;
      queue_size = video_frames_.size();
      max_queue = debug_max_queue_;
    }
    const uint64_t pacing_late =
        debug_pacing_late_.load(std::memory_order_relaxed);
    std::cerr << "[encoded relay " << relay_id_
              << " debug] codec=h264"
              << " in_cb=" << in_cb << " tu_out=" << tu_out
              << " queue=" << queue_size << " max_queue=" << max_queue
              << " pacing_late=" << pacing_late << std::endl;
  }

  void PostEvent(const char* name) {
    EncodableMap event;
    event[EncodableValue("event")] = EncodableValue(name);
    PostEvent(EncodableValue(event));
  }

  void PostEvent(const EncodableValue& event) {
    std::shared_ptr<EventChannelProxy> channel;
    TaskRunner* task_runner = nullptr;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      channel = event_channel_;
      task_runner = task_runner_;
    }
    if (!channel) {
      return;
    }

    // The callbacks usually run on the network thread. Post to the platform
    // thread explicitly instead of touching the event sink from there.
    if (task_runner) {
      task_runner->EnqueueTask([channel, event]() { channel->Success(event); });
    } else {
      channel->Success(event);
    }
  }

  const std::string relay_id_;
  scoped_refptr<RTCVideoSource> video_source_;
  scoped_refptr<RTCAudioSource> audio_source_;
  std::shared_ptr<EventChannelProxy> event_channel_;
  TaskRunner* task_runner_;
  std::function<void()> key_frame_requester_;

  std::mutex mutex_;
  std::condition_variable audio_cv_;
  std::thread audio_thread_;
  std::deque<std::vector<int16_t>> audio_units_;
  uint8_t audio_sequence_ = 0;
  std::condition_variable video_cv_;
  std::thread video_thread_;
  std::deque<PendingVideoFrame> video_frames_;
  size_t queued_video_bytes_ = 0;
  uint64_t video_generation_ = 0;

  bool stopped_ = false;
  bool seen_key_frame_ = false;
  bool logged_unsupported_codec_ = false;
  bool logged_large_audio_packet_ = false;
  // Set while the stream switched parameters; cleared by the next key frame.
  // Logged once per episode so the drop counter stays readable in the log.
  bool dropping_frames_ = false;
  bool logged_resolution_change_ = false;
  // Reported once when CreateEncoded() first refuses a frame, so a stream that
  // cannot be relayed at all is visible without one line per frame.
  bool logged_create_failed_ = false;
  uint64_t queue_overflow_count_ = 0;

  const RelayDebugConfig debug_config_;
  std::chrono::steady_clock::time_point last_debug_summary_;
  uint64_t debug_in_cb_ = 0;
  uint64_t debug_tu_out_ = 0;
  size_t debug_max_queue_ = 0;
  uint32_t debug_last_rtp_ = 0;
  bool has_debug_last_rtp_ = false;
  std::atomic<uint64_t> debug_pacing_late_{0};

  RelayStats stats_;
};

void RelayKeyFrameSink::OnKeyFrameRequest() {
  if (auto relay = sink_.lock()) {
    relay->RequestKeyFrame();
  }
}

class EncodedRelayFrameObserver : public RTCEncodedVideoFrameObserver,
                                  public RTCEncodedAudioFrameObserver,
                                  public RefCountInterface {
 public:
  explicit EncodedRelayFrameObserver(std::shared_ptr<RelaySink> sink)
      : sink_(std::move(sink)) {}

  void OnEncodedVideoFrame(const uint8_t* data,
                           size_t size,
                           RTCEncodedVideoCodec codec,
                           bool is_key_frame,
                           int width,
                           int height,
                           uint32_t rtp_timestamp) override {
    sink_->OnEncodedVideoFrame(data, size, codec, is_key_frame, width, height,
                               rtp_timestamp);
  }

  void OnEncodedAudioFrame(const uint8_t* data,
                           size_t size,
                           const char* mime_type,
                           uint32_t rtp_timestamp) override {
    (void)rtp_timestamp;
    sink_->OnEncodedAudioFrame(data, size, mime_type);
  }

 private:
  std::shared_ptr<RelaySink> sink_;
};

}  // namespace

struct FlutterEncodedRelay::RelayState {
  std::string id;
  std::string peer_connection_id;
  scoped_refptr<RTCRtpReceiver> receiver;
  scoped_refptr<RTCRtpReceiver> audio_receiver;
  scoped_refptr<RTCVideoSource> source;
  scoped_refptr<RTCAudioSource> audio_source;
  scoped_refptr<EncodedRelayFrameObserver> observer;
  std::shared_ptr<RelaySink> sink;
  // Track ids only: the tracks are owned by local_tracks_ until the app
  // disposes the stream/track, and keeping strong refs here would retain
  // disposed tracks until the relay itself ends.
  std::vector<std::string> track_ids;
  std::vector<std::string> audio_track_ids;
};

#else

struct FlutterEncodedRelay::RelayState {};

#endif  // FLUTTER_WEBRTC_ENCODED_RELAY

FlutterEncodedRelay::FlutterEncodedRelay(FlutterWebRTCBase* base)
    : base_(base) {}

FlutterEncodedRelay::~FlutterEncodedRelay() {
  DisposeAll();
}

bool FlutterEncodedRelay::IsSupported() const {
#if defined(FLUTTER_WEBRTC_ENCODED_RELAY)
  return true;
#else
  return false;
#endif
}

bool FlutterEncodedRelay::HandleEncodedRelayMethodCall(
    const MethodCallProxy& method_call,
    std::unique_ptr<MethodResultProxy> result,
    std::unique_ptr<MethodResultProxy>* out_result) {
  const std::string& name = method_call.method_name();

  if (name == "encodedRelayIsSupported") {
    result->Success(EncodableValue(IsSupported()));
    return true;
  }

  if (!IsEncodedRelayMethodName(name)) {
    *out_result = std::move(result);
    return false;
  }

  if (!method_call.arguments()) {
    result->Error("Bad Arguments", "Null arguments received");
    return true;
  }
  const EncodableMap params = GetValue<EncodableMap>(*method_call.arguments());

#if defined(FLUTTER_WEBRTC_ENCODED_RELAY)
  if (name == "createEncodedRelay") {
    CreateEncodedRelay(params, std::move(result));
  } else if (name == "encodedRelayGetStats") {
    EncodedRelayGetStats(params, std::move(result));
  } else if (name == "encodedRelayRequestKeyFrame") {
    RequestKeyFrame(params, std::move(result));
  } else if (name == "encodedRelaySetPreviewEnabled") {
    SetPreviewEnabledMethod(params, std::move(result));
  } else if (name == "encodedRelaySetPassthroughEnabled") {
    SetPassthroughEnabledMethod(params, std::move(result));
  } else if (name == "disposeEncodedRelay") {
    DisposeRelayMethod(params, std::move(result));
  }
#else
  (void)params;
  result->Error("EncodedRelayUnsupported",
                "This build does not include encoded relay support");
#endif
  return true;
}

void FlutterEncodedRelay::CreateEncodedRelay(
    const EncodableMap& params,
    std::unique_ptr<MethodResultProxy> result) {
#if defined(FLUTTER_WEBRTC_ENCODED_RELAY)
  const std::string peer_connection_id =
      findString(params, "peerConnectionId");
  const std::string receiver_id = findString(params, "receiverId");
  const std::string audio_receiver_id = findString(params, "audioReceiverId");
  if (peer_connection_id.empty() || receiver_id.empty()) {
    result->Error("createEncodedRelayFailed",
                  "peerConnectionId and receiverId are required");
    return;
  }

  RTCPeerConnection* pc = base_->PeerConnectionForId(peer_connection_id);
  if (pc == nullptr) {
    result->Error("createEncodedRelayFailed", "peerConnection is null");
    return;
  }

  scoped_refptr<RTCRtpReceiver> receiver =
      base_->GetRtpReceiverById(pc, receiver_id);
  if (!receiver.get()) {
    result->Error("createEncodedRelayFailed", "receiver is null");
    return;
  }
  if (receiver->media_type() != RTCMediaType::VIDEO) {
    result->Error("createEncodedRelayFailed", "receiver is not video");
    return;
  }

  scoped_refptr<RTCRtpReceiver> audio_receiver;
  if (!audio_receiver_id.empty()) {
    audio_receiver = base_->GetRtpReceiverById(pc, audio_receiver_id);
    if (!audio_receiver.get()) {
      result->Error("createEncodedRelayFailed", "audio receiver is null");
      return;
    }
    if (audio_receiver->media_type() != RTCMediaType::AUDIO) {
      result->Error("createEncodedRelayFailed",
                    "audio receiver is not audio");
      return;
    }
  }

  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& entry : relays_) {
      const std::shared_ptr<RelayState>& state = entry.second;
      const bool video_conflict =
          state->receiver.get() == receiver.get() ||
          (audio_receiver.get() != nullptr &&
           state->receiver.get() == audio_receiver.get());
      const bool audio_conflict =
          (audio_receiver.get() != nullptr &&
           state->audio_receiver.get() != nullptr &&
           state->audio_receiver.get() == audio_receiver.get()) ||
          (state->audio_receiver.get() != nullptr &&
           state->audio_receiver.get() == receiver.get());
      if (video_conflict || audio_conflict) {
        result->Error("createEncodedRelayFailed",
                      "receiver already has an active encoded relay");
        return;
      }
    }
  }

  const std::string relay_id = base_->GenerateUUID();
  const std::string channel_name =
      std::string(kEncodedRelayEventPrefix) + relay_id;
  std::shared_ptr<EventChannelProxy> event_channel(
      EventChannelProxy::Create(base_->messenger_, base_->task_runner_,
                                channel_name)
          .release());

  scoped_refptr<RTCMediaConstraints> constraints =
      base_->ParseMediaConstraints(EncodableMap());
  scoped_refptr<RTCVideoSource> source =
      base_->factory_->CreateCustomVideoSource(
          std::string("encoded_relay_") + relay_id, constraints);
  if (!source.get()) {
    result->Error("createEncodedRelayFailed",
                  "failed to create the relay video source");
    return;
  }

  scoped_refptr<RTCAudioSource> audio_source;
  if (audio_receiver.get()) {
    audio_source = base_->factory_->CreateAudioSource(
        std::string("encoded_relay_audio_") + relay_id,
        RTCAudioSource::SourceType::kCustom);
    if (!audio_source.get()) {
      result->Error("createEncodedRelayFailed",
                    "failed to create the relay audio source");
      return;
    }
  }

  std::shared_ptr<RelaySink> sink = std::make_shared<RelaySink>(
      relay_id, source, audio_source, event_channel, base_->task_runner_,
      [receiver]() { receiver->RequestKeyFrame(); });
  scoped_refptr<EncodedRelayFrameObserver> observer(
      new RefCountedObject<EncodedRelayFrameObserver>(sink));

  auto state = std::make_shared<RelayState>();
  state->id = relay_id;
  state->peer_connection_id = peer_connection_id;
  state->receiver = receiver;
  state->audio_receiver = audio_receiver;
  state->source = source;
  state->audio_source = audio_source;
  state->observer = observer;
  state->sink = sink;

  bool preview_enabled = false;
  auto preview_it = params.find(EncodableValue("previewEnabled"));
  if (preview_it != params.end() && TypeIs<bool>(preview_it->second)) {
    preview_enabled = GetValue<bool>(preview_it->second);
  }
  // Set the flag before the observer exists so that creating the receiver's
  // frame transformer picks it up.
  if (preview_enabled) {
    receiver->SetEncodedVideoFrameDecodingEnabled(true);
  }

  receiver->SetEncodedVideoFrameObserver(observer.get());
  if (preview_enabled) {
    receiver->RequestKeyFrame();
  }
  if (audio_receiver.get()) {
    audio_receiver->SetEncodedAudioFrameObserver(observer.get());
  }

  {
    std::lock_guard<std::mutex> lock(mutex_);
    relays_[relay_id] = state;
  }

  EncodableMap response;
  response[EncodableValue("relayId")] = EncodableValue(relay_id);
  result->Success(EncodableValue(response));
#else
  (void)params;
  result->Error("EncodedRelayUnsupported",
                "This build does not include encoded relay support");
#endif
}

void FlutterEncodedRelay::EncodedRelayGetStats(
    const EncodableMap& params,
    std::unique_ptr<MethodResultProxy> result) {
#if defined(FLUTTER_WEBRTC_ENCODED_RELAY)
  const std::string relay_id = findString(params, "relayId");
  std::shared_ptr<RelaySink> sink;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = relays_.find(relay_id);
    if (it != relays_.end()) {
      sink = it->second->sink;
    }
  }
  if (!sink) {
    result->Error("encodedRelayGetStatsFailed", "relay is null");
    return;
  }

  const RelayStats stats = sink->Snapshot();
  EncodableMap response;
  response[EncodableValue("frames")] = EncodableValue(stats.frames);
  response[EncodableValue("keyFrames")] = EncodableValue(stats.key_frames);
  response[EncodableValue("dropped")] = EncodableValue(stats.dropped);
  response[EncodableValue("width")] =
      EncodableValue(static_cast<int32_t>(stats.width));
  response[EncodableValue("height")] =
      EncodableValue(static_cast<int32_t>(stats.height));
  response[EncodableValue("codec")] = EncodableValue(stats.codec);
  response[EncodableValue("audioPackets")] =
      EncodableValue(stats.audio_packets);
  response[EncodableValue("audioDropped")] =
      EncodableValue(stats.audio_dropped);
  result->Success(EncodableValue(response));
#else
  (void)params;
  result->Error("EncodedRelayUnsupported",
                "This build does not include encoded relay support");
#endif
}

void FlutterEncodedRelay::RequestKeyFrame(
    const EncodableMap& params,
    std::unique_ptr<MethodResultProxy> result) {
#if defined(FLUTTER_WEBRTC_ENCODED_RELAY)
  const std::string relay_id = findString(params, "relayId");
  scoped_refptr<RTCRtpReceiver> receiver;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = relays_.find(relay_id);
    if (it != relays_.end()) {
      receiver = it->second->receiver;
    }
  }
  if (!receiver.get()) {
    result->Error("encodedRelayRequestKeyFrameFailed", "relay is null");
    return;
  }
  receiver->RequestKeyFrame();
  result->Success();
#else
  (void)params;
  result->Error("EncodedRelayUnsupported",
                "This build does not include encoded relay support");
#endif
}

void FlutterEncodedRelay::SetPreviewEnabledMethod(
    const EncodableMap& params,
    std::unique_ptr<MethodResultProxy> result) {
#if defined(FLUTTER_WEBRTC_ENCODED_RELAY)
  auto enabled_it = params.find(EncodableValue("enabled"));
  if (enabled_it == params.end() || !TypeIs<bool>(enabled_it->second)) {
    result->Error("encodedRelaySetPreviewEnabledFailed",
                  "enabled must be a bool");
    return;
  }
  const bool enabled = GetValue<bool>(enabled_it->second);

  const std::string relay_id = findString(params, "relayId");
  scoped_refptr<RTCRtpReceiver> receiver;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = relays_.find(relay_id);
    if (it != relays_.end()) {
      receiver = it->second->receiver;
    }
  }
  if (!receiver.get()) {
    result->Error("encodedRelaySetPreviewEnabledFailed", "relay is null");
    return;
  }
  receiver->SetEncodedVideoFrameDecodingEnabled(enabled);
  if (enabled) {
    // Resume at a key frame. Best effort: OBS ignores PLI but emits a key
    // frame every one to two seconds, so a freshly enabled preview may take
    // a moment and can briefly look broken until one arrives.
    receiver->RequestKeyFrame();
  }
  result->Success();
#else
  (void)params;
  result->Error("EncodedRelayUnsupported",
                "This build does not include encoded relay support");
#endif
}

void FlutterEncodedRelay::SetPassthroughEnabledMethod(
    const EncodableMap& params,
    std::unique_ptr<MethodResultProxy> result) {
#if defined(FLUTTER_WEBRTC_ENCODED_RELAY)
  auto enabled_it = params.find(EncodableValue("enabled"));
  if (enabled_it == params.end() || !TypeIs<bool>(enabled_it->second)) {
    result->Error("encodedRelaySetPassthroughEnabledFailed",
                  "enabled must be a bool");
    return;
  }
  const bool enabled = GetValue<bool>(enabled_it->second);
#if defined(FLUTTER_WEBRTC_HAS_PASSTHROUGH_TOGGLE)
  libwebrtc::SetEncodedRelayPassthroughEnabled(enabled);
#else
  // Older libwebrtc-wrapper artifacts predate rtc_encoded_relay_control.h and
  // have no toggle. Accept the call as a no-op so the Dart API still works
  // until the artifact pin is updated.
  (void)enabled;
#endif
  result->Success();
#else
  (void)params;
  result->Error("EncodedRelayUnsupported",
                "This build does not include encoded relay support");
#endif
}

void FlutterEncodedRelay::DisposeRelayMethod(
    const EncodableMap& params,
    std::unique_ptr<MethodResultProxy> result) {
#if defined(FLUTTER_WEBRTC_ENCODED_RELAY)
  const std::string relay_id = findString(params, "relayId");
  DisposeRelay(relay_id, true);
  result->Success();
#else
  (void)params;
  result->Error("EncodedRelayUnsupported",
                "This build does not include encoded relay support");
#endif
}

void FlutterEncodedRelay::GetDisplayMediaFromEncodedRelay(
    const std::string& source_id,
    const EncodableMap& constraints,
    std::unique_ptr<MethodResultProxy> result) {
#if defined(FLUTTER_WEBRTC_ENCODED_RELAY)
  if (!IsEncodedRelaySourceId(source_id) ||
      source_id.size() <= sizeof(kEncodedRelaySourcePrefix) - 1) {
    result->Error("GetDisplayMediaFailed",
                  "video->deviceId->exact is not a relay source id");
    return;
  }
  const std::string relay_id =
      source_id.substr(sizeof(kEncodedRelaySourcePrefix) - 1);

  const EncodableMap video = findMap(constraints, "video");
  const bool wants_audio = WantsAudio(constraints);
  if (video.find(EncodableValue("cursor")) != video.end()) {
    std::cerr << "[encoded relay " << relay_id
              << "] ignoring cursor; the relay is a passthrough" << std::endl;
  }
  const EncodableMap mandatory = findMap(video, "mandatory");
  if (mandatory.find(EncodableValue("maxWidth")) != mandatory.end() ||
      mandatory.find(EncodableValue("maxHeight")) != mandatory.end()) {
    std::cerr << "[encoded relay " << relay_id
              << "] ignoring maxWidth/maxHeight; the relay cannot scale"
              << std::endl;
  }

  scoped_refptr<RTCVideoSource> source;
  scoped_refptr<RTCAudioSource> audio_source;
  std::shared_ptr<RelayState> state;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = relays_.find(relay_id);
    if (it != relays_.end()) {
      state = it->second;
      source = state->source;
      audio_source = state->audio_source;
    }
  }
  if (!state || !source.get()) {
    result->Error("GetDisplayMediaFailed", "relay not found");
    return;
  }
  if (wants_audio && !audio_source.get()) {
    std::cerr << "[encoded relay " << relay_id
              << "] the relay has no audio receiver; returning video only"
              << std::endl;
  }

  // A new track starts without the frames already sent to older tracks, so
  // wait for the next key frame before relaying deltas to it and ask the
  // sender for one.
  if (state->sink) {
    state->sink->WaitForKeyFrame();
  }
  if (state->receiver.get()) {
    state->receiver->RequestKeyFrame();
  }

  const std::string stream_id = base_->GenerateUUID();
  scoped_refptr<RTCMediaStream> stream =
      base_->factory_->CreateStream(stream_id.c_str());
  scoped_refptr<RTCVideoTrack> track =
      base_->factory_->CreateVideoTrack(source, stream_id.c_str());
  if (!stream.get() || !track.get()) {
    result->Error("GetDisplayMediaFailed",
                  "failed to create the relay video track");
    return;
  }

  scoped_refptr<RTCAudioTrack> audio_track;
  if (wants_audio && audio_source.get()) {
    audio_track = base_->factory_->CreateAudioTrack(
        audio_source, base_->GenerateUUID().c_str());
    if (!audio_track.get()) {
      std::cerr << "[encoded relay " << relay_id
                << "] failed to create the relay audio track" << std::endl;
    }
  }

  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = relays_.find(relay_id);
    if (it == relays_.end() || it->second != state) {
      result->Error("GetDisplayMediaFailed", "relay ended");
      return;
    }
    it->second->track_ids.push_back(track->id().std_string());
    if (audio_track.get()) {
      it->second->audio_track_ids.push_back(audio_track->id().std_string());
    }
  }

  stream->AddTrack(track);
  base_->local_tracks_[track->id().std_string()] = track;

  EncodableMap info;
  info[EncodableValue("id")] = EncodableValue(track->id().std_string());
  info[EncodableValue("label")] = EncodableValue(track->id().std_string());
  info[EncodableValue("kind")] = EncodableValue(track->kind().std_string());
  info[EncodableValue("enabled")] = EncodableValue(track->enabled());
  EncodableMap audio_info;
  if (audio_track.get()) {
    stream->AddTrack(audio_track);
    base_->local_tracks_[audio_track->id().std_string()] = audio_track;
    audio_info[EncodableValue("id")] =
        EncodableValue(audio_track->id().std_string());
    audio_info[EncodableValue("label")] =
        EncodableValue(audio_track->id().std_string());
    audio_info[EncodableValue("kind")] =
        EncodableValue(audio_track->kind().std_string());
    audio_info[EncodableValue("enabled")] =
        EncodableValue(audio_track->enabled());
  }

  EncodableList video_tracks;
  video_tracks.push_back(EncodableValue(info));
  EncodableList audio_tracks;
  if (!audio_info.empty()) {
    audio_tracks.push_back(EncodableValue(audio_info));
  }

  EncodableMap response;
  response[EncodableValue("streamId")] = EncodableValue(stream_id);
  response[EncodableValue("audioTracks")] = EncodableValue(audio_tracks);
  response[EncodableValue("videoTracks")] = EncodableValue(video_tracks);
  base_->local_streams_[stream_id] = stream;
  result->Success(EncodableValue(response));
#else
  (void)source_id;
  (void)constraints;
  result->Error("EncodedRelayUnsupported",
                "This build does not include encoded relay support");
#endif
}

void FlutterEncodedRelay::DisposeEncodedRelaysForPeerConnection(
    const std::string& peer_connection_id) {
#if defined(FLUTTER_WEBRTC_ENCODED_RELAY)
  std::vector<std::string> relay_ids;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& entry : relays_) {
      if (entry.second->peer_connection_id == peer_connection_id) {
        relay_ids.push_back(entry.first);
      }
    }
  }
  for (const std::string& relay_id : relay_ids) {
    DisposeRelay(relay_id, true);
  }
#else
  (void)peer_connection_id;
#endif
}

void FlutterEncodedRelay::DisposeRelay(const std::string& relay_id,
                                       bool notify) {
#if defined(FLUTTER_WEBRTC_ENCODED_RELAY)
  std::shared_ptr<RelayState> state;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = relays_.find(relay_id);
    if (it == relays_.end()) {
      return;
    }
    state = it->second;
    relays_.erase(it);
  }

  // SetEncodedVideoFrameObserver(nullptr) must return before the observer and
  // the sink are released; patch 01 holds a lock while invoking the observer.
  // Clear the preview flag first so no frame is decoded after detach.
  if (state->receiver.get()) {
    state->receiver->SetEncodedVideoFrameDecodingEnabled(false);
    state->receiver->SetEncodedVideoFrameObserver(nullptr);
  }
  if (state->audio_receiver.get()) {
    state->audio_receiver->SetEncodedAudioFrameObserver(nullptr);
  }
  if (state->sink) {
    state->sink->Stop(notify);
  }

  if (notify && base_->event_channel()) {
    auto signal_track_ended = [this](const std::string& track_id) {
      auto it = base_->local_tracks_.find(track_id);
      if (it == base_->local_tracks_.end() || !it->second.get()) {
        // The app already disposed the stream/track; do not retain or signal
        // a track that no longer exists.
        return;
      }
      it->second->set_enabled(false);
      EncodableMap event;
      event[EncodableValue("event")] =
          EncodableValue("onDesktopCaptureEnded");
      event[EncodableValue("trackId")] = EncodableValue(track_id);
      base_->event_channel()->Success(EncodableValue(event));
    };
    for (const std::string& track_id : state->track_ids) {
      signal_track_ended(track_id);
    }
    for (const std::string& track_id : state->audio_track_ids) {
      signal_track_ended(track_id);
    }
  }

  state->track_ids.clear();
  state->audio_track_ids.clear();
  state->observer = nullptr;
  state->source = nullptr;
  state->audio_source = nullptr;
  state->receiver = nullptr;
  state->audio_receiver = nullptr;
#else
  (void)relay_id;
  (void)notify;
#endif
}

void FlutterEncodedRelay::DisposeAll() {
  std::vector<std::string> relay_ids;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& entry : relays_) {
      relay_ids.push_back(entry.first);
    }
  }
  for (const std::string& relay_id : relay_ids) {
    DisposeRelay(relay_id, false);
  }
}

}  // namespace flutter_webrtc_plugin
