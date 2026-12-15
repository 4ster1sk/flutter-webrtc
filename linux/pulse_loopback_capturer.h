#ifndef PULSE_LOOPBACK_CAPTURER_H_
#define PULSE_LOOPBACK_CAPTURER_H_

#ifdef __linux__

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>

#include "loopback_capturer.h"

// Forward-declare libpulse handles so this header can be included without
// requiring PulseAudio development headers to be installed.
struct pa_context;
struct pa_sink_info;
struct pa_sink_input_info;
struct pa_stream;
struct pa_threaded_mainloop;

namespace flutter_webrtc_plugin {

// Frame contract fed to RTCAudioSource::CaptureFrame:
// 16-bit signed PCM, 48 kHz, stereo (480 frames = 960 samples per 10 ms).
inline constexpr int kPulseLoopbackBitsPerSample = 16;
inline constexpr int kPulseLoopbackSampleRate = 48000;
inline constexpr size_t kPulseLoopbackChannels = 2;
inline constexpr size_t kPulseLoopbackFramesPer10ms =
    kPulseLoopbackSampleRate / 100;  // 480
inline constexpr size_t kPulseLoopbackSamplesPer10ms =
    kPulseLoopbackFramesPer10ms * kPulseLoopbackChannels;  // 960
// Cap per-stream buffered audio at 100 ms to prevent latency buildup when
// bursts arrive faster than the 10 ms feeder cadence.
inline constexpr size_t kPulseLoopbackMaxBufferedSamples =
    kPulseLoopbackSamplesPer10ms * 10;  // 9600

// Pure helper: returns true when |pid_str| (from PA_PROP_APPLICATION_PROCESS_ID)
// parses as a positive integer equal to |excluded_pid|.
bool ShouldExcludeSinkInputPid(const char* pid_str, int64_t excluded_pid);

// Pure helper: returns true when |dev_name| (from pa_stream_get_device_name)
// identifies a sink monitor source rather than a physical input (microphone).
// Accepts exact match with |expected_monitor_source| (when non-empty) or a
// name ending with ".monitor".
bool IsMonitorSourceName(const char* dev_name,
                         const std::string& expected_monitor_source);

// Pure helper: saturating-adds up to |count| samples from |buffer| into |acc|,
// consuming the read samples from |buffer|.
void AccumulateFromSampleBuffer(std::deque<int16_t>& buffer,
                                int32_t* acc,
                                size_t count);

// Pure helper: appends |samples| to |buffer|, dropping the oldest samples if
// the total would exceed |max_samples|.
void PushSamplesBounded(std::deque<int16_t>& buffer,
                        const int16_t* samples,
                        size_t count,
                        size_t max_samples);

// Pure helper: saturates |acc| into 16-bit signed PCM |out|.
void ClampMixedSamples(const int32_t* acc, int16_t* out, size_t count);

// Linux PulseAudio / PipeWire (pipewire-pulse) implementation of
// LoopbackCapturer with self-process exclusion.
//
// Instead of recording the default sink's ".monitor" (which would include
// this application's own voice-call playback and echo remote participants
// back to them), this capturer subscribes to SINK_INPUT events via the async
// libpulse API and attaches a dedicated monitor pa_stream
// (pa_stream_set_monitor_stream) to every sink-input whose
// application.process.id != getpid(). A 10 ms feeder thread mixes all active
// streams into a single 48 kHz stereo S16LE frame for RTCAudioSource.
//
// Locking invariant (prevents deadlocks):
//   - Lock order is strictly: pa_threaded_mainloop_lock -> streams_mutex_.
//   - FeederThread ONLY acquires streams_mutex_ and never calls libpulse APIs.
//   - Stop() joins FeederThread before locking pa_threaded_mainloop.
class PulseLoopbackCapturer : public LoopbackCapturer {
 public:
  explicit PulseLoopbackCapturer(const std::string& source_id);
  ~PulseLoopbackCapturer() override;

  bool Start(scoped_refptr<RTCAudioSource> source) override;
  void Stop() override;

 private:
  struct MonitoredStream {
    PulseLoopbackCapturer* owner = nullptr;
    uint32_t sink_input_index = 0;
    uint32_t sink_index = 0;
    std::string monitor_source_name;
    std::string app_name;
    pa_stream* stream = nullptr;
    // Protected by owner->streams_mutex_.
    std::deque<int16_t> samples;
    // Handles odd-byte splits from pa_stream_peek (16-bit PCM = 2 bytes/sample).
    bool has_pending_byte = false;
    uint8_t pending_byte = 0;
  };

  // Libpulse callbacks (invoked on the pa_threaded_mainloop thread).
  static void ContextStateCallback(pa_context* c, void* userdata);
  static void SubscribeCallback(pa_context* c,
                                int event_type,
                                uint32_t idx,
                                void* userdata);
  static void SinkInfoListCallback(pa_context* c,
                                   const pa_sink_info* info,
                                   int eol,
                                   void* userdata);
  static void SinkInfoCallback(pa_context* c,
                               const pa_sink_info* info,
                               int eol,
                               void* userdata);
  static void SinkInputInfoCallback(pa_context* c,
                                    const pa_sink_input_info* info,
                                    int eol,
                                    void* userdata);
  static void StreamStateCallback(pa_stream* s, void* userdata);
  static void StreamReadCallback(pa_stream* s, size_t nbytes, void* userdata);

  // Must be called on the mainloop thread (or under pa_threaded_mainloop_lock).
  void HandleSinkInfo(const pa_sink_info* info);
  void HandleSinkInputInfo(const pa_sink_input_info* info);
  void AttachMonitorStreamLocked(uint32_t sink_input_index,
                                 uint32_t sink_index,
                                 const std::string& monitor_source_name,
                                 const std::string& app_name);
  void DetachMonitorStreamLocked(uint32_t sink_input_index);
  void DetachAllStreamsLocked();

  // 10 ms pacing & mixing thread.
  void FeederThread();

  int64_t excluded_pid_ = 0;

  scoped_refptr<RTCAudioSource> source_;
  std::atomic<bool> running_{false};

  pa_threaded_mainloop* mainloop_ = nullptr;
  pa_context* context_ = nullptr;

  // Accessed ONLY on the pa_threaded_mainloop thread (or under
  // pa_threaded_mainloop_lock).
  std::map<uint32_t, std::string> sink_monitors_;
  std::map<uint32_t, std::set<uint32_t>> pending_sink_inputs_;

  // Map structure is mutated ONLY under pa_threaded_mainloop_lock (and
  // synchronized with FeederThread via streams_mutex_).
  std::mutex streams_mutex_;
  std::map<uint32_t, std::unique_ptr<MonitoredStream>> streams_;

  std::mutex feeder_mutex_;
  std::condition_variable feeder_cv_;
  std::thread feeder_thread_;
};

}  // namespace flutter_webrtc_plugin

#endif  // __linux__
#endif  // PULSE_LOOPBACK_CAPTURER_H_
