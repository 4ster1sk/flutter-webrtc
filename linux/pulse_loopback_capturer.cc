// Linux system-audio (loopback) capture with self-process exclusion for
// flutter_webrtc.
//
// Uses the asynchronous libpulse API (pa_threaded_mainloop + pa_context +
// pa_stream_set_monitor_stream) to monitor every PulseAudio / PipeWire-Pulse
// sink-input whose application.process.id does not match getpid(), then mixes
// them into 10 ms 48 kHz stereo S16LE frames for RTCAudioSource::CaptureFrame.
//
// Compiled only when the plugin build found libpulse (HAVE_LIBPULSE, set in
// linux/CMakeLists.txt); otherwise this translation unit is empty and
// CreateLoopbackCapturer returns nullptr.

#if defined(__linux__) && defined(HAVE_LIBPULSE)

#include "pulse_loopback_capturer.h"

#include <pulse/context.h>
#include <pulse/error.h>
#include <pulse/introspect.h>
#include <pulse/proplist.h>
#include <pulse/stream.h>
#include <pulse/subscribe.h>
#include <pulse/thread-mainloop.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <vector>

namespace flutter_webrtc_plugin {

// ---------------------------------------------------------------------------
// Pure helpers (unit-testable without a running PulseAudio server)
// ---------------------------------------------------------------------------

bool ShouldExcludeSinkInputPid(const char* pid_str, int64_t excluded_pid) {
  if (!pid_str || pid_str[0] < '0' || pid_str[0] > '9' || excluded_pid <= 0) {
    return false;
  }
  errno = 0;
  char* end = nullptr;
  const long long parsed = std::strtoll(pid_str, &end, 10);
  if (errno == ERANGE || end == pid_str || *end != '\0' || parsed <= 0) {
    return false;
  }
  return static_cast<int64_t>(parsed) == excluded_pid;
}

bool IsMonitorSourceName(const char* dev_name,
                         const std::string& expected_monitor_source) {
  if (!dev_name || dev_name[0] == '\0') {
    return false;
  }
  const std::string name(dev_name);
  if (!expected_monitor_source.empty() && name == expected_monitor_source) {
    return true;
  }
  constexpr const char kMonitorSuffix[] = ".monitor";
  constexpr size_t kSuffixLen = sizeof(kMonitorSuffix) - 1;
  return name.size() > kSuffixLen &&
         name.compare(name.size() - kSuffixLen, kSuffixLen, kMonitorSuffix) ==
             0;
}

void PushSamplesBounded(std::deque<int16_t>& buffer,
                        const int16_t* samples,
                        size_t count,
                        size_t max_samples) {
  if (count == 0 || max_samples == 0) {
    return;
  }
  if (count >= max_samples) {
    buffer.clear();
    const size_t offset = count - max_samples;
    buffer.insert(buffer.end(), samples + offset, samples + count);
    return;
  }
  const size_t total = buffer.size() + count;
  if (total > max_samples) {
    const size_t drop = total - max_samples;
    buffer.erase(buffer.begin(),
                 buffer.begin() + static_cast<std::ptrdiff_t>(drop));
  }
  buffer.insert(buffer.end(), samples, samples + count);
}

void AccumulateFromSampleBuffer(std::deque<int16_t>& buffer,
                                int32_t* acc,
                                size_t count) {
  const size_t available = std::min(buffer.size(), count);
  for (size_t i = 0; i < available; ++i) {
    acc[i] += static_cast<int32_t>(buffer.front());
    buffer.pop_front();
  }
}

void ClampMixedSamples(const int32_t* acc, int16_t* out, size_t count) {
  for (size_t i = 0; i < count; ++i) {
    out[i] = static_cast<int16_t>(
        std::clamp<int32_t>(acc[i], -32768, 32767));
  }
}

// ---------------------------------------------------------------------------
// PulseLoopbackCapturer
// ---------------------------------------------------------------------------

PulseLoopbackCapturer::PulseLoopbackCapturer(const std::string& /*source_id*/)
    : excluded_pid_(static_cast<int64_t>(getpid())) {}

PulseLoopbackCapturer::~PulseLoopbackCapturer() {
  Stop();
}

void PulseLoopbackCapturer::ContextStateCallback(pa_context* /*c*/,
                                                 void* userdata) {
  auto* self = static_cast<PulseLoopbackCapturer*>(userdata);
  if (self && self->mainloop_) {
    pa_threaded_mainloop_signal(self->mainloop_, 0);
  }
}

void PulseLoopbackCapturer::SubscribeCallback(pa_context* c,
                                              int event_type,
                                              uint32_t idx,
                                              void* userdata) {
  auto* self = static_cast<PulseLoopbackCapturer*>(userdata);
  if (!self || !self->running_) {
    return;
  }
  const int facility = event_type & PA_SUBSCRIPTION_EVENT_FACILITY_MASK;
  const int op_type = event_type & PA_SUBSCRIPTION_EVENT_TYPE_MASK;

  if (facility == PA_SUBSCRIPTION_EVENT_SINK) {
    if (op_type == PA_SUBSCRIPTION_EVENT_REMOVE) {
      self->sink_monitors_.erase(idx);
      self->pending_sink_inputs_.erase(idx);
      return;
    }
    if (op_type == PA_SUBSCRIPTION_EVENT_NEW ||
        op_type == PA_SUBSCRIPTION_EVENT_CHANGE) {
      pa_operation* op =
          pa_context_get_sink_info_by_index(c, idx, SinkInfoCallback, self);
      if (op) {
        pa_operation_unref(op);
      }
    }
    return;
  }

  if (facility != PA_SUBSCRIPTION_EVENT_SINK_INPUT) {
    return;
  }
  if (op_type == PA_SUBSCRIPTION_EVENT_REMOVE) {
    for (auto& kv : self->pending_sink_inputs_) {
      kv.second.erase(idx);
    }
    self->DetachMonitorStreamLocked(idx);
    return;
  }
  if (op_type == PA_SUBSCRIPTION_EVENT_NEW ||
      op_type == PA_SUBSCRIPTION_EVENT_CHANGE) {
    pa_operation* op = pa_context_get_sink_input_info(
        c, idx, SinkInputInfoCallback, self);
    if (op) {
      pa_operation_unref(op);
    }
  }
}

void PulseLoopbackCapturer::SinkInfoListCallback(pa_context* c,
                                                 const pa_sink_info* info,
                                                 int eol,
                                                 void* userdata) {
  auto* self = static_cast<PulseLoopbackCapturer*>(userdata);
  if (!self || !self->running_) {
    return;
  }
  if (eol > 0) {
    // All existing sinks are now cached; enumerate existing sink-inputs.
    pa_operation* list_op = pa_context_get_sink_input_info_list(
        c, SinkInputInfoCallback, self);
    if (list_op) {
      pa_operation_unref(list_op);
    }
    return;
  }
  if (eol < 0 || !info) {
    return;
  }
  self->HandleSinkInfo(info);
}

void PulseLoopbackCapturer::SinkInfoCallback(pa_context* /*c*/,
                                             const pa_sink_info* info,
                                             int eol,
                                             void* userdata) {
  auto* self = static_cast<PulseLoopbackCapturer*>(userdata);
  if (!self || !self->running_) {
    return;
  }
  if (eol != 0 || !info) {
    return;
  }
  self->HandleSinkInfo(info);
}

void PulseLoopbackCapturer::SinkInputInfoCallback(
    pa_context* /*c*/,
    const pa_sink_input_info* info,
    int eol,
    void* userdata) {
  auto* self = static_cast<PulseLoopbackCapturer*>(userdata);
  if (!self || !self->running_) {
    return;
  }
  if (eol != 0 || !info) {
    return;
  }
  self->HandleSinkInputInfo(info);
}

void PulseLoopbackCapturer::StreamStateCallback(pa_stream* s, void* userdata) {
  auto* ms = static_cast<MonitoredStream*>(userdata);
  if (!ms || !ms->owner) {
    return;
  }
  const pa_stream_state_t state = pa_stream_get_state(s);
  if (state == PA_STREAM_READY) {
    const char* dev_name = pa_stream_get_device_name(s);
    if (!IsMonitorSourceName(dev_name, ms->monitor_source_name)) {
      const uint32_t idx = ms->sink_input_index;
      PulseLoopbackCapturer* owner = ms->owner;
      std::cerr << "[LoopbackCapturer] Refusing non-monitor device '"
                << (dev_name ? dev_name : "(null)") << "' for sink-input #"
                << idx << " (expected '" << ms->monitor_source_name
                << "'); detaching to prevent microphone capture.\n";
      owner->DetachMonitorStreamLocked(idx);
      return;
    }
    std::cerr << "[LoopbackCapturer] Monitor stream ready: sink-input #"
              << ms->sink_input_index << " (app='" << ms->app_name
              << "', sink=#" << ms->sink_index << ", dev='"
              << (dev_name ? dev_name : "") << "')\n";
    return;
  }
  if (state == PA_STREAM_FAILED || state == PA_STREAM_TERMINATED) {
    const uint32_t idx = ms->sink_input_index;
    PulseLoopbackCapturer* owner = ms->owner;
    if (state == PA_STREAM_FAILED && owner->context_) {
      std::cerr << "[LoopbackCapturer] Monitor stream for sink-input #" << idx
                << " failed: "
                << pa_strerror(pa_context_errno(owner->context_)) << "\n";
    }
    // Detach immediately; ms is destroyed inside DetachMonitorStreamLocked.
    owner->DetachMonitorStreamLocked(idx);
  }
}

void PulseLoopbackCapturer::StreamReadCallback(pa_stream* s,
                                               size_t /*nbytes*/,
                                               void* userdata) {
  auto* ms = static_cast<MonitoredStream*>(userdata);
  if (!ms || !ms->owner || !ms->owner->running_) {
    return;
  }

  std::vector<int16_t> chunk;
  while (pa_stream_readable_size(s) > 0) {
    const void* data = nullptr;
    size_t length = 0;
    if (pa_stream_peek(s, &data, &length) < 0) {
      break;
    }
    if (length == 0) {
      // No data available yet; do not call pa_stream_drop when data == nullptr
      // and length == 0.
      break;
    }
    if (data != nullptr) {
      const auto* bytes = static_cast<const uint8_t*>(data);
      size_t offset = 0;
      if (ms->has_pending_byte) {
        const uint16_t raw = static_cast<uint16_t>(ms->pending_byte) |
                             (static_cast<uint16_t>(bytes[0]) << 8);
        chunk.push_back(static_cast<int16_t>(raw));
        ms->has_pending_byte = false;
        offset = 1;
      }
      const size_t remaining = length - offset;
      const size_t sample_count = remaining / sizeof(int16_t);
      if (sample_count > 0) {
        const size_t old_size = chunk.size();
        chunk.resize(old_size + sample_count);
        std::memcpy(chunk.data() + old_size, bytes + offset,
                    sample_count * sizeof(int16_t));
      }
      if ((remaining % sizeof(int16_t)) != 0) {
        ms->pending_byte = bytes[length - 1];
        ms->has_pending_byte = true;
      }
    } else {
      // Hole in the stream: discard any dangling odd byte so subsequent 16-bit
      // samples remain aligned.
      ms->has_pending_byte = false;
      ms->pending_byte = 0;
    }
    // Always drop both real data and holes (data == nullptr && length > 0).
    pa_stream_drop(s);
  }

  if (!chunk.empty()) {
    std::lock_guard<std::mutex> lock(ms->owner->streams_mutex_);
    PushSamplesBounded(ms->samples, chunk.data(), chunk.size(),
                       kPulseLoopbackMaxBufferedSamples);
  }
}

void PulseLoopbackCapturer::HandleSinkInfo(const pa_sink_info* info) {
  if (!info->monitor_source_name || info->monitor_source_name[0] == '\0') {
    return;
  }
  sink_monitors_[info->index] = info->monitor_source_name;

  auto pending_it = pending_sink_inputs_.find(info->index);
  if (pending_it == pending_sink_inputs_.end()) {
    return;
  }
  std::set<uint32_t> pending = std::move(pending_it->second);
  pending_sink_inputs_.erase(pending_it);

  if (!context_ || !running_) {
    return;
  }
  for (uint32_t sink_input_idx : pending) {
    pa_operation* op = pa_context_get_sink_input_info(
        context_, sink_input_idx, SinkInputInfoCallback, this);
    if (op) {
      pa_operation_unref(op);
    }
  }
}

void PulseLoopbackCapturer::HandleSinkInputInfo(
    const pa_sink_input_info* info) {
  const char* pid_str =
      info->proplist
          ? pa_proplist_gets(info->proplist, PA_PROP_APPLICATION_PROCESS_ID)
          : nullptr;
  if (ShouldExcludeSinkInputPid(pid_str, excluded_pid_)) {
    // Ensure we never monitor our own process's playback.
    DetachMonitorStreamLocked(info->index);
    return;
  }
  if (info->sink == PA_INVALID_INDEX) {
    return;
  }

  auto existing = streams_.find(info->index);
  if (existing != streams_.end()) {
    if (existing->second && existing->second->sink_index == info->sink) {
      return;
    }
    // The sink-input moved to another sink; re-attach on the new sink's
    // monitor source.
    DetachMonitorStreamLocked(info->index);
  }

  auto mon_it = sink_monitors_.find(info->sink);
  if (mon_it == sink_monitors_.end() || mon_it->second.empty()) {
    // Sink info not yet cached; resolve the sink's monitor_source_name first
    // rather than ever passing dev=nullptr to pa_stream_connect_record.
    pending_sink_inputs_[info->sink].insert(info->index);
    if (context_ && running_) {
      pa_operation* op = pa_context_get_sink_info_by_index(
          context_, info->sink, SinkInfoCallback, this);
      if (op) {
        pa_operation_unref(op);
      }
    }
    return;
  }

  const char* app =
      info->proplist
          ? pa_proplist_gets(info->proplist, PA_PROP_APPLICATION_NAME)
          : nullptr;
  const std::string app_name =
      (app && app[0] != '\0')
          ? app
          : ((info->name && info->name[0] != '\0') ? info->name : "unknown");
  AttachMonitorStreamLocked(info->index, info->sink, mon_it->second, app_name);
}

void PulseLoopbackCapturer::AttachMonitorStreamLocked(
    uint32_t sink_input_index,
    uint32_t sink_index,
    const std::string& monitor_source_name,
    const std::string& app_name) {
  if (!context_ || !running_ || monitor_source_name.empty()) {
    return;
  }

  const pa_sample_spec ss = {
      /*format=*/PA_SAMPLE_S16LE,
      /*rate=*/kPulseLoopbackSampleRate,
      /*channels=*/static_cast<uint8_t>(kPulseLoopbackChannels),
  };

  pa_stream* stream =
      pa_stream_new(context_, "System audio loopback", &ss, nullptr);
  if (!stream) {
    std::cerr << "[LoopbackCapturer] pa_stream_new failed for sink-input #"
              << sink_input_index << "\n";
    return;
  }

  if (pa_stream_set_monitor_stream(stream, sink_input_index) < 0) {
    std::cerr << "[LoopbackCapturer] pa_stream_set_monitor_stream failed for "
                 "sink-input #"
              << sink_input_index << ": "
              << pa_strerror(pa_context_errno(context_)) << "\n";
    pa_stream_unref(stream);
    return;
  }

  auto ms = std::make_unique<MonitoredStream>();
  ms->owner = this;
  ms->sink_input_index = sink_input_index;
  ms->sink_index = sink_index;
  ms->monitor_source_name = monitor_source_name;
  ms->app_name = app_name;
  ms->stream = stream;

  pa_stream_set_state_callback(stream, StreamStateCallback, ms.get());
  pa_stream_set_read_callback(stream, StreamReadCallback, ms.get());

  pa_buffer_attr attr;
  attr.maxlength = static_cast<uint32_t>(-1);
  attr.tlength = static_cast<uint32_t>(-1);
  attr.prebuf = static_cast<uint32_t>(-1);
  attr.minreq = static_cast<uint32_t>(-1);
  attr.fragsize =
      static_cast<uint32_t>(kPulseLoopbackSamplesPer10ms * sizeof(int16_t));

  // Always pass the sink's monitor_source_name explicitly; passing nullptr
  // connects to the default recording source (the physical microphone).
  const auto flags = static_cast<pa_stream_flags_t>(PA_STREAM_ADJUST_LATENCY);
  if (pa_stream_connect_record(stream, monitor_source_name.c_str(), &attr,
                               flags) < 0) {
    std::cerr << "[LoopbackCapturer] pa_stream_connect_record failed for "
                 "sink-input #"
              << sink_input_index << " on '" << monitor_source_name << "': "
              << pa_strerror(pa_context_errno(context_)) << "\n";
    pa_stream_set_state_callback(stream, nullptr, nullptr);
    pa_stream_set_read_callback(stream, nullptr, nullptr);
    pa_stream_unref(stream);
    return;
  }

  std::lock_guard<std::mutex> lock(streams_mutex_);
  streams_[sink_input_index] = std::move(ms);
}

void PulseLoopbackCapturer::DetachMonitorStreamLocked(
    uint32_t sink_input_index) {
  std::unique_ptr<MonitoredStream> removed;
  {
    std::lock_guard<std::mutex> lock(streams_mutex_);
    auto it = streams_.find(sink_input_index);
    if (it == streams_.end()) {
      return;
    }
    removed = std::move(it->second);
    streams_.erase(it);
  }
  if (removed && removed->stream) {
    pa_stream_set_read_callback(removed->stream, nullptr, nullptr);
    pa_stream_set_state_callback(removed->stream, nullptr, nullptr);
    pa_stream_disconnect(removed->stream);
    pa_stream_unref(removed->stream);
    removed->stream = nullptr;
  }
}

void PulseLoopbackCapturer::DetachAllStreamsLocked() {
  std::map<uint32_t, std::unique_ptr<MonitoredStream>> old_streams;
  {
    std::lock_guard<std::mutex> lock(streams_mutex_);
    old_streams.swap(streams_);
  }
  for (auto& kv : old_streams) {
    auto& ms = kv.second;
    if (ms && ms->stream) {
      pa_stream_set_read_callback(ms->stream, nullptr, nullptr);
      pa_stream_set_state_callback(ms->stream, nullptr, nullptr);
      pa_stream_disconnect(ms->stream);
      pa_stream_unref(ms->stream);
      ms->stream = nullptr;
    }
  }
}

bool PulseLoopbackCapturer::Start(scoped_refptr<RTCAudioSource> source) {
  if (running_) {
    return true;
  }

  source_ = source;
  mainloop_ = pa_threaded_mainloop_new();
  if (!mainloop_) {
    source_ = nullptr;
    return false;
  }

  context_ = pa_context_new(pa_threaded_mainloop_get_api(mainloop_),
                            "flutter_webrtc_loopback");
  if (!context_) {
    pa_threaded_mainloop_free(mainloop_);
    mainloop_ = nullptr;
    source_ = nullptr;
    return false;
  }

  pa_context_set_state_callback(context_, ContextStateCallback, this);

  if (pa_threaded_mainloop_start(mainloop_) < 0) {
    pa_context_set_state_callback(context_, nullptr, nullptr);
    pa_context_unref(context_);
    context_ = nullptr;
    pa_threaded_mainloop_free(mainloop_);
    mainloop_ = nullptr;
    source_ = nullptr;
    return false;
  }

  bool ready = false;
  pa_threaded_mainloop_lock(mainloop_);
  if (pa_context_connect(context_, nullptr, PA_CONTEXT_NOFLAGS, nullptr) >= 0) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(3);
    for (;;) {
      const pa_context_state_t st = pa_context_get_state(context_);
      if (st == PA_CONTEXT_READY) {
        ready = true;
        break;
      }
      if (st == PA_CONTEXT_FAILED || st == PA_CONTEXT_TERMINATED) {
        break;
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        break;
      }
      pa_threaded_mainloop_unlock(mainloop_);
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      pa_threaded_mainloop_lock(mainloop_);
    }
  }

  if (!ready) {
    pa_context_set_state_callback(context_, nullptr, nullptr);
    if (PA_CONTEXT_IS_GOOD(pa_context_get_state(context_))) {
      pa_context_disconnect(context_);
    }
    pa_context_unref(context_);
    context_ = nullptr;
    pa_threaded_mainloop_unlock(mainloop_);
    pa_threaded_mainloop_stop(mainloop_);
    pa_threaded_mainloop_free(mainloop_);
    mainloop_ = nullptr;
    source_ = nullptr;
    std::cerr << "[LoopbackCapturer] Could not connect to PulseAudio / "
                 "PipeWire-Pulse; system-audio capture unavailable.\n";
    return false;
  }

  running_ = true;

  // Subscribe to sink and sink-input events before enumerating so sinks or
  // streams created concurrently are not missed.
  pa_context_set_subscribe_callback(
      context_,
      [](pa_context* c, pa_subscription_event_type_t t, uint32_t idx,
         void* userdata) {
        SubscribeCallback(c, static_cast<int>(t), idx, userdata);
      },
      this);
  const auto sub_mask = static_cast<pa_subscription_mask_t>(
      PA_SUBSCRIPTION_MASK_SINK | PA_SUBSCRIPTION_MASK_SINK_INPUT);
  pa_operation* sub_op =
      pa_context_subscribe(context_, sub_mask, nullptr, nullptr);
  if (sub_op) {
    pa_operation_unref(sub_op);
  }

  // Enumerate sinks first so every sink's monitor_source_name is cached before
  // SinkInfoListCallback triggers pa_context_get_sink_input_info_list.
  pa_operation* sink_list_op =
      pa_context_get_sink_info_list(context_, SinkInfoListCallback, this);
  if (sink_list_op) {
    pa_operation_unref(sink_list_op);
  }

  pa_threaded_mainloop_unlock(mainloop_);

  feeder_thread_ = std::thread(&PulseLoopbackCapturer::FeederThread, this);
  return true;
}

void PulseLoopbackCapturer::Stop() {
  if (!running_.exchange(false)) {
    return;
  }

  // Wake and join FeederThread BEFORE locking pa_threaded_mainloop so there is
  // never a lock-order inversion.
  feeder_cv_.notify_all();
  if (feeder_thread_.joinable()) {
    feeder_thread_.join();
  }

  if (mainloop_) {
    pa_threaded_mainloop_lock(mainloop_);
    DetachAllStreamsLocked();
    sink_monitors_.clear();
    pending_sink_inputs_.clear();
    if (context_) {
      pa_context_set_subscribe_callback(context_, nullptr, nullptr);
      pa_context_set_state_callback(context_, nullptr, nullptr);
      if (PA_CONTEXT_IS_GOOD(pa_context_get_state(context_))) {
        pa_context_disconnect(context_);
      }
      pa_context_unref(context_);
      context_ = nullptr;
    }
    pa_threaded_mainloop_unlock(mainloop_);
    pa_threaded_mainloop_stop(mainloop_);
    pa_threaded_mainloop_free(mainloop_);
    mainloop_ = nullptr;
  }

  source_ = nullptr;
}

void PulseLoopbackCapturer::FeederThread() {
  std::vector<int32_t> acc(kPulseLoopbackSamplesPer10ms, 0);
  std::vector<int16_t> out(kPulseLoopbackSamplesPer10ms, 0);

  auto next_tick = std::chrono::steady_clock::now();
  while (running_) {
    next_tick += std::chrono::milliseconds(10);
    {
      std::unique_lock<std::mutex> lock(feeder_mutex_);
      feeder_cv_.wait_until(lock, next_tick, [this] { return !running_.load(); });
    }
    if (!running_) {
      break;
    }
    // Prevent catch-up burst after system sleep or scheduler stall.
    const auto now = std::chrono::steady_clock::now();
    if (now - next_tick > std::chrono::milliseconds(50)) {
      next_tick = now;
    }

    std::fill(acc.begin(), acc.end(), 0);
    {
      std::lock_guard<std::mutex> lock(streams_mutex_);
      for (auto& kv : streams_) {
        if (kv.second) {
          AccumulateFromSampleBuffer(kv.second->samples, acc.data(),
                                     kPulseLoopbackSamplesPer10ms);
        }
      }
    }
    ClampMixedSamples(acc.data(), out.data(), kPulseLoopbackSamplesPer10ms);

    if (source_) {
      source_->CaptureFrame(out.data(), kPulseLoopbackBitsPerSample,
                            kPulseLoopbackSampleRate, kPulseLoopbackChannels,
                            kPulseLoopbackFramesPer10ms);
    }
  }
}

}  // namespace flutter_webrtc_plugin

#endif  // __linux__ && HAVE_LIBPULSE
