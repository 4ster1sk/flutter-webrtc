#include "flutter_screen_capture.h"
#include "flutter_encoded_relay.h"
#include "flutter_utf8_sanitize.h"

#include "task_runner.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace flutter_webrtc_plugin {

namespace {

// Waits, for a bounded time, until `capturer` holds the only reference left,
// so that the capturer is destroyed on the calling thread when this returns
// rather than on whichever thread happens to let go of it last. Callers move
// their reference in, so that `capturer` is the caller's only one.
void ReleaseOnCurrentThread(scoped_refptr<RTCDesktopCapturer> capturer) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (std::chrono::steady_clock::now() < deadline) {
    // AddRef returns the new count, so 2 means `capturer` is the only owner.
    const int count = capturer->AddRef();
    capturer->Release();
    if (count <= 2) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

// Requested capture dimensions are clamped to this range. The lower bound is
// the smallest output I420 can represent (2x2), so a value the caller asked for
// is never silently enlarged. The upper bound is a defensive limit: a larger
// request is already a no-op for the downscaler (scale >= 1 passes frames
// through), but clamping keeps a bogus value from reaching arithmetic and
// allocation sizes that assume a sane resolution.
constexpr double kMinRequestedDimension = 2.0;
constexpr double kMaxRequestedDimension = 16384.0;

// Reads a positive numeric constraint, accepting a double, an integer or a
// numeric string: the same map carries values that Dart encoded as num, and
// browser-style constraints are often strings ("1280"). Returns 0 when the key
// is absent, is not numeric, or is not positive, which callers treat as "no
// limit".
double FindPositiveNumber(const EncodableMap& map, const std::string& key) {
  auto it = map.find(EncodableValue(key));
  if (it == map.end()) {
    return 0.0;
  }
  const EncodableValue& value = it->second;
  double number = 0.0;
  if (TypeIs<double>(value)) {
    number = GetValue<double>(value);
  } else if (TypeIs<int32_t>(value)) {
    number = GetValue<int32_t>(value);
  } else if (TypeIs<int64_t>(value)) {
    number = static_cast<double>(GetValue<int64_t>(value));
  } else if (TypeIs<std::string>(value)) {
    const std::string& text = GetValue<std::string>(value);
    char* end = nullptr;
    const double parsed = std::strtod(text.c_str(), &end);
    if (end == text.c_str() || *end != '\0') {
      return 0.0;
    }
    number = parsed;
  } else {
    return 0.0;
  }
  if (!std::isfinite(number) || number <= 0.0) {
    return 0.0;
  }
  return number;
}

int ClampRequestedDimension(double value) {
  if (value <= 0.0) {
    return 0;
  }
  return static_cast<int>(
      (std::min)((std::max)(value, kMinRequestedDimension),
                 kMaxRequestedDimension));
}

// One destination column's horizontal taps, in 8-bit fixed point. Kept at
// namespace scope so the downscaler can reuse a single table across frames.
struct BilinearTap {
  int x0;
  int x1;
  int weight;
};

// Bilinear scale of one I420 plane. Strides are respected and the source taps
// are clamped to the plane, so no read goes outside `src_w` x `src_h`.
// `taps` is scratch storage owned by the caller and reused across frames.
void ScalePlaneBilinear(const uint8_t* src, int src_stride, int src_w,
                        int src_h, uint8_t* dst, int dst_stride, int dst_w,
                        int dst_h, std::vector<BilinearTap>& taps) {
  if (taps.size() < static_cast<size_t>(dst_w)) {
    taps.resize(static_cast<size_t>(dst_w));
  }
  for (int x = 0; x < dst_w; ++x) {
    // Maps the destination pixel centre onto source pixel centres in 16.16
    // fixed point: (((2 * x + 1) * src_w / dst_w) - 1) * 32768.
    const int64_t sx_fp =
        (static_cast<int64_t>(2 * x + 1) * src_w * 32768) / dst_w - 32768;
    int x0 = static_cast<int>(sx_fp >> 16);
    if (x0 < 0) {
      x0 = 0;
    } else if (x0 > src_w - 1) {
      x0 = src_w - 1;
    }
    const int x1 = x0 + 1 < src_w ? x0 + 1 : x0;
    taps[x] = {x0, x1, static_cast<int>((sx_fp >> 8) & 0xFF)};
  }
  for (int y = 0; y < dst_h; ++y) {
    const int64_t sy_fp =
        (static_cast<int64_t>(2 * y + 1) * src_h * 32768) / dst_h - 32768;
    int y0 = static_cast<int>(sy_fp >> 16);
    if (y0 < 0) {
      y0 = 0;
    } else if (y0 > src_h - 1) {
      y0 = src_h - 1;
    }
    const int y1 = y0 + 1 < src_h ? y0 + 1 : y0;
    const int wy = static_cast<int>((sy_fp >> 8) & 0xFF);
    const uint8_t* row0 = src + static_cast<size_t>(y0) * src_stride;
    const uint8_t* row1 = src + static_cast<size_t>(y1) * src_stride;
    uint8_t* out = dst + static_cast<size_t>(y) * dst_stride;
    for (int x = 0; x < dst_w; ++x) {
      const BilinearTap& tap = taps[x];
      const int iw = 256 - tap.weight;
      const int top = row0[tap.x0] * iw + row0[tap.x1] * tap.weight;
      const int bottom = row1[tap.x0] * iw + row1[tap.x1] * tap.weight;
      out[x] = static_cast<uint8_t>(
          (top * (256 - wy) + bottom * wy + 32768) >> 16);
    }
  }
}

// Downscales I420 frames to fit within a maximum width and/or height, keeping
// the aspect ratio. The prebuilt libwebrtc does not interpret maxWidth and
// maxHeight on a desktop source, so the plugin applies them here. Frames that
// already fit are returned untouched; this never upscales.
class I420Downscaler : public RTCVideoProcessor {
 public:
  I420Downscaler(int max_width, int max_height)
      : max_width_(max_width), max_height_(max_height) {}

  scoped_refptr<RTCVideoFrame> Process(
      scoped_refptr<RTCVideoFrame> frame) override {
    if (frame.get() == nullptr) {
      return frame;
    }
    const int src_width = frame->width();
    const int src_height = frame->height();
    const uint8_t* src_y = frame->DataY();
    const uint8_t* src_u = frame->DataU();
    const uint8_t* src_v = frame->DataV();
    if (src_width < 2 || src_height < 2 || src_y == nullptr ||
        src_u == nullptr || src_v == nullptr) {
      return frame;
    }

    double scale = 1.0;
    if (max_width_ > 0) {
      scale = (std::min)(scale, static_cast<double>(max_width_) / src_width);
    }
    if (max_height_ > 0) {
      scale = (std::min)(scale, static_cast<double>(max_height_) / src_height);
    }
    if (scale >= 1.0) {
      return frame;
    }

    // U and V are subsampled by two in both directions, so keep both output
    // dimensions even (and at least 2) to keep the chroma planes exact halves.
    const int dst_width =
        (std::max)(2, static_cast<int>(src_width * scale) & ~1);
    const int dst_height =
        (std::max)(2, static_cast<int>(src_height * scale) & ~1);
    if (dst_width >= src_width && dst_height >= src_height) {
      return frame;
    }

    const int src_chroma_width = (src_width + 1) / 2;
    const int src_chroma_height = (src_height + 1) / 2;
    const int dst_chroma_width = dst_width / 2;
    const int dst_chroma_height = dst_height / 2;

    // Reuse the scratch planes between frames; only a resolution change resizes
    // them. Every output byte written below is overwritten, so stale contents
    // do not matter. Process() is serialized on the capture thread, and
    // RemoveProcessor() waits for any call in flight, so sharing these members
    // across frames is safe.
    const size_t y_size = static_cast<size_t>(dst_width) * dst_height;
    const size_t uv_size =
        static_cast<size_t>(dst_chroma_width) * dst_chroma_height;
    if (scratch_y_.size() != y_size) {
      scratch_y_.resize(y_size);
    }
    if (scratch_u_.size() != uv_size || scratch_v_.size() != uv_size) {
      scratch_u_.resize(uv_size);
      scratch_v_.resize(uv_size);
    }

    ScalePlaneBilinear(src_y, frame->StrideY(), src_width, src_height,
                       scratch_y_.data(), dst_width, dst_width, dst_height,
                       taps_);
    ScalePlaneBilinear(src_u, frame->StrideU(), src_chroma_width,
                       src_chroma_height, scratch_u_.data(), dst_chroma_width,
                       dst_chroma_width, dst_chroma_height, taps_);
    ScalePlaneBilinear(src_v, frame->StrideV(), src_chroma_width,
                       src_chroma_height, scratch_v_.data(), dst_chroma_width,
                       dst_chroma_width, dst_chroma_height, taps_);

    // RTCVideoFrame::Create() copies the planes into its own I420 buffer (it
    // calls webrtc::I420Buffer::Copy), so the scratch buffers above can be
    // reused for the next frame.
    return RTCVideoFrame::Create(
        dst_width, dst_height, scratch_y_.data(), dst_width,
        scratch_u_.data(), dst_chroma_width, scratch_v_.data(),
        dst_chroma_width);
  }

 private:
  // 0 means "no limit" for that axis.
  const int max_width_;
  const int max_height_;

  // Frame-sized scratch planes and the horizontal tap table, reused per frame
  // to avoid a malloc/free cycle at the capture rate.
  std::vector<uint8_t> scratch_y_;
  std::vector<uint8_t> scratch_u_;
  std::vector<uint8_t> scratch_v_;
  std::vector<BilinearTap> taps_;
};

#ifdef __linux__
// Matches libwebrtc's DesktopCapturer::IsRunningUnderWayland(): XDG_SESSION_TYPE
// starting with "wayland" and WAYLAND_DISPLAY set.
bool IsRunningUnderWayland() {
  const char* session_type = std::getenv("XDG_SESSION_TYPE");
  if (!session_type || std::strncmp(session_type, "wayland", 7) != 0) {
    return false;
  }
  const char* wayland_display = std::getenv("WAYLAND_DISPLAY");
  return wayland_display != nullptr && wayland_display[0] != '\0';
}

// Placeholder MediaSource for Wayland xdg-desktop-portal capture when the
// caller passes source_id == "0" without calling getDesktopSources() first.
// Avoiding BuildDesktopSourcesList() prevents libwebrtc's
// RTCDesktopMediaListImpl from opening a first portal dialog right before
// CreateDesktopCapturer() opens the actual capture portal dialog.
//
// `source_id_` is placed as the first data member (immediately after the
// vtable pointer) to match libwebrtc's MediaSourceImpl layout where
// CreateDesktopCapturer reads `source.id` at offset sizeof(void*).
class WaylandPortalMediaSource : public MediaSource {
 public:
  WaylandPortalMediaSource() = default;

  int AddRef() const override {
    return ref_count_.fetch_add(1, std::memory_order_relaxed) + 1;
  }

  int Release() const override {
    const int count = ref_count_.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (count == 0) {
      delete this;
    }
    return count;
  }

  string id() const override { return string(std::to_string(source_id_)); }

  string name() const override { return string("Wayland Portal"); }

  portable::vector<unsigned char> thumbnail() const override {
    return portable::vector<unsigned char>();
  }

  DesktopType type() const override { return DesktopType::kScreen; }

  bool UpdateThumbnail() override { return false; }

 private:
  ~WaylandPortalMediaSource() override = default;

  int64_t source_id_ = 0;
  mutable std::atomic<int> ref_count_{0};
};
#endif

}  // namespace

// libwebrtc keeps raw pointers to its media list and capturer observers. It
// checks them on one thread and calls them on the signaling thread, without
// synchronization, and it can still call them while the plugin is torn down
// (for example, a thumbnail finishing, or a capturer stopping when the
// factory is released). Clearing the pointer with DeRegister...Observer() is
// not safe for the same reason. So libwebrtc is given this proxy instead of
// the FlutterScreenCapture itself. Detach() turns every later call into a
// no-op, and the proxy is intentionally never freed.
class FlutterScreenCapture::ObserverProxy : public MediaListObserver,
                                            public DesktopCapturerObserver {
 public:
  explicit ObserverProxy(FlutterScreenCapture* target) : target_(target) {}

  // Waits for a call in progress to return.
  void Detach() {
    std::lock_guard<std::mutex> lock(mutex_);
    target_ = nullptr;
  }

  void OnMediaSourceAdded(scoped_refptr<MediaSource> source) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (target_) {
      target_->OnMediaSourceAdded(source);
    }
  }

  void OnMediaSourceRemoved(scoped_refptr<MediaSource> source) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (target_) {
      target_->OnMediaSourceRemoved(source);
    }
  }

  void OnMediaSourceNameChanged(scoped_refptr<MediaSource> source) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (target_) {
      target_->OnMediaSourceNameChanged(source);
    }
  }

  void OnMediaSourceThumbnailChanged(
      scoped_refptr<MediaSource> source) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (target_) {
      target_->OnMediaSourceThumbnailChanged(source);
    }
  }

  void OnStart(scoped_refptr<RTCDesktopCapturer> capturer) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (target_) {
      target_->OnStart(capturer);
    }
  }

  void OnPaused(scoped_refptr<RTCDesktopCapturer> capturer) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (target_) {
      target_->OnPaused(capturer);
    }
  }

  void OnStop(scoped_refptr<RTCDesktopCapturer> capturer) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (target_) {
      target_->OnStop(capturer);
    }
  }

  void OnError(scoped_refptr<RTCDesktopCapturer> capturer) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (target_) {
      target_->OnError(capturer);
    }
  }

 private:
  std::mutex mutex_;
  FlutterScreenCapture* target_;
};

FlutterScreenCapture::FlutterScreenCapture(FlutterWebRTCBase* base)
    : base_(base), observer_proxy_(new ObserverProxy(this)) {
  // Started here rather than in the initializer list, so that every member
  // the loop uses is constructed first.
  worker_thread_ = std::thread([this] { WorkerLoop(); });
}

FlutterScreenCapture::~FlutterScreenCapture() {
  closing_ = true;

  // From here on libwebrtc callbacks no longer reach this object.
  observer_proxy_->Detach();

  // Detach and free the downscalers while `base_` (which owns the video
  // source registry) is still alive.
  ReleaseScalers(true);

  // The loopback capturer is a member, but stop it before the members are
  // destroyed so its capture thread is joined before `base_` goes away.
  StopLoopback();

  // Stop the capturers that are still running, so that their capture loops
  // end now. They are destroyed later, when the factory is released, and
  // that joins each capture thread.
  std::vector<scoped_refptr<RTCDesktopCapturer>> capturers;
  {
    std::lock_guard<std::mutex> lock(capturers_mutex_);
    capturers.swap(active_capturers_);
  }
  for (auto& capturer : capturers) {
    capturer->Stop();
  }

  StopWorker();
}

void FlutterScreenCapture::StopLoopback() {
  std::lock_guard<std::mutex> lock(loopback_mutex_);
  StopLoopbackLocked();
}

void FlutterScreenCapture::StopLoopbackLocked() {
  if (loopback_capturer_) {
    // Stop() before destroying the capturer so a capture thread that is still
    // reading its PCM source is joined while that source is alive; the
    // destructors call Stop() again, which both implementations make a no-op.
    loopback_capturer_->Stop();
    loopback_capturer_.reset();
  }
  loopback_audio_source_ = nullptr;
  loopback_video_capturer_ = nullptr;
}

void FlutterScreenCapture::ReleaseScalers(bool include_running) {
  std::vector<ScreenShareScaler> released;
  {
    std::lock_guard<std::mutex> lock(scalers_mutex_);
    auto it = scalers_.begin();
    while (it != scalers_.end()) {
      if (include_running || it->stopped) {
        released.push_back(std::move(*it));
        it = scalers_.erase(it);
      } else {
        ++it;
      }
    }
  }
  // Detach each processor before `released` goes out of scope and frees it.
  for (ScreenShareScaler& scaler : released) {
    // If the track was already disposed, RemoveVideoSourceForId() detached the
    // processor and erased the entry, so this returns false without touching a
    // destroyed source. Otherwise it detaches here and waits for a Process()
    // call in flight to return. Either way the processor is now unreachable
    // from the source and is freed when `released` goes out of scope.
    base_->RemoveVideoProcessor(scaler.track_id, scaler.processor.get());
  }
}

std::string FlutterScreenCapture::TakeDesktopCaptureTrackId(
    RTCDesktopCapturer* capturer) {
  auto it = desktop_capture_tracks_.find(capturer);
  if (it == desktop_capture_tracks_.end()) {
    return std::string();
  }
  std::string track_id = std::move(it->second);
  desktop_capture_tracks_.erase(it);
  return track_id;
}

void FlutterScreenCapture::NotifyDesktopCaptureEnded(
    const std::string& track_id) {
  // OnStop/OnError usually run on the capture thread (a track dispose can also
  // deliver them on the platform thread), so do not report during teardown,
  // when the event channel may already be going away. The observer proxy is
  // detached before the channel is destroyed, so a callback still in flight
  // finishes here before teardown continues.
  if (track_id.empty() || closing_) {
    return;
  }
  EncodableMap info;
  info[EncodableValue("event")] = EncodableValue("onDesktopCaptureEnded");
  info[EncodableValue("trackId")] = EncodableValue(track_id);
  base_->event_channel()->Success(EncodableValue(info));
}

void FlutterScreenCapture::StopWorker() {
  {
    std::lock_guard<std::mutex> lock(worker_mutex_);
    worker_stopping_ = true;
  }
  worker_cv_.notify_all();
#ifdef _WIN32
  // The task in progress may be enumerating or capturing windows of this
  // process, which sends messages to this thread and waits for the answer.
  // Keep answering sent messages until the worker is done. Posted messages
  // are left in the queue.
  while (!worker_exited_) {
    MsgWaitForMultipleObjects(0, nullptr, FALSE, 10, QS_SENDMESSAGE);
    MSG msg;
    PeekMessage(&msg, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
  }
#endif
  if (worker_thread_.joinable()) {
    worker_thread_.join();
  }
}

void FlutterScreenCapture::PostToWorker(std::function<void()> task) {
  {
    std::lock_guard<std::mutex> lock(worker_mutex_);
    if (worker_stopping_) {
      return;
    }
    worker_tasks_.push_back(std::move(task));
  }
  worker_cv_.notify_one();
}

void FlutterScreenCapture::WorkerLoop() {
  for (;;) {
    std::function<void()> task;
    {
      std::unique_lock<std::mutex> lock(worker_mutex_);
      worker_cv_.wait(
          lock, [this] { return worker_stopping_ || !worker_tasks_.empty(); });
      if (worker_stopping_) {
        break;
      }
      task = std::move(worker_tasks_.front());
      worker_tasks_.pop_front();
    }
    task();
  }
  // Drop the tasks still queued on this thread rather than the destructor's.
  // A queued task may hold the last reference to a stopped capturer, and
  // releasing that reference joins the capturer's thread.
  std::deque<std::function<void()>> dropped;
  {
    std::lock_guard<std::mutex> lock(worker_mutex_);
    dropped.swap(worker_tasks_);
  }
  dropped.clear();
  worker_exited_ = true;
}

void FlutterScreenCapture::PostResult(std::function<void()> reply) {
  if (closing_) {
    return;
  }
  if (base_->task_runner_) {
    base_->task_runner_->EnqueueTask(std::move(reply));
  } else {
    reply();
  }
}

std::vector<scoped_refptr<MediaSource>>
FlutterScreenCapture::SourcesSnapshot() {
  std::lock_guard<std::mutex> lock(sources_mutex_);
  return sources_;
}

scoped_refptr<MediaSource> FlutterScreenCapture::FindSource(
    const std::string& source_id) {
  std::lock_guard<std::mutex> lock(sources_mutex_);
  scoped_refptr<MediaSource> source;
  for (auto src : sources_) {
    if (src->id().std_string() == source_id) {
      source = src;
    }
  }
  return source;
}

bool FlutterScreenCapture::BuildDesktopSourcesList(const EncodableList& types,
                                                   bool force_reload) {
  std::lock_guard<std::mutex> build_lock(build_mutex_);
  size_t size = types.size();
  std::vector<scoped_refptr<MediaSource>> sources;
  // Publishes whatever was built so far, also when an unknown type stops the
  // build early, as the list was always left that way before.
  auto publish = [this, &sources]() {
    std::lock_guard<std::mutex> lock(sources_mutex_);
    sources_ = std::move(sources);
  };
  for (size_t i = 0; i < size; i++) {
    std::string type_str = GetValue<std::string>(types[i]);
    DesktopType desktop_type = DesktopType::kScreen;
    if (type_str == "screen") {
      desktop_type = DesktopType::kScreen;
    } else if (type_str == "window") {
#ifdef __linux__
      // libwebrtc's RTCDesktopMediaListImpl only sets allow_pipewire for
      // kScreen, so requesting kWindow on Wayland returns nullptr from
      // CreateWindowCapturer and dereferences it inside libwebrtc (SIGSEGV).
      if (IsRunningUnderWayland()) {
        continue;
      }
#endif
      desktop_type = DesktopType::kWindow;
    } else {
      publish();
      return false;
    }
    scoped_refptr<RTCDesktopMediaList> source_list;
    auto it = medialist_.find(desktop_type);
    if (it != medialist_.end()) {
      source_list = (*it).second;
    } else {
      source_list = base_->desktop_device_->GetDesktopMediaList(desktop_type);
      source_list->RegisterMediaListObserver(observer_proxy_);
      medialist_[desktop_type] = source_list;
    }
#ifdef __linux__
    try {
      source_list->UpdateSourceList(force_reload, false);
    } catch (...) {
      continue;
    }
#else
    source_list->UpdateSourceList(force_reload, false);
#endif
    int count = source_list->GetSourceCount();
    for (int j = 0; j < count; j++) {
      sources.push_back(source_list->GetSource(j));
    }
  }
  publish();
  return true;
}

void FlutterScreenCapture::GetDesktopSources(
    const EncodableList& types,
    std::unique_ptr<MethodResultProxy> result) {
  std::shared_ptr<MethodResultProxy> shared_result(std::move(result));
  PostToWorker([this, types, shared_result]() {
    if (!BuildDesktopSourcesList(types, true)) {
      PostResult([shared_result]() {
        shared_result->Error("Bad Arguments", "Failed to get desktop sources");
      });
      return;
    }

    EncodableList sources;
    for (auto source : SourcesSnapshot()) {
      EncodableMap info;
      info[EncodableValue("id")] = EncodableValue(source->id().std_string());
      info[EncodableValue("name")] =
          EncodableValue(SanitizeUtf8ForFlutter(source->name().std_string()));
      info[EncodableValue("type")] =
          EncodableValue(source->type() == kWindow ? "window" : "screen");
      // TODO "thumbnailSize"
      info[EncodableValue("thumbnailSize")] = EncodableMap{
          {EncodableValue("width"), EncodableValue(0)},
          {EncodableValue("height"), EncodableValue(0)},
      };
      sources.push_back(EncodableValue(info));
    }

    auto map = EncodableMap();
    map[EncodableValue("sources")] = sources;
    PostResult([shared_result, map]() {
      shared_result->Success(EncodableValue(map));
    });
  });
}

void FlutterScreenCapture::UpdateDesktopSources(
    const EncodableList& types,
    std::unique_ptr<MethodResultProxy> result) {
  std::shared_ptr<MethodResultProxy> shared_result(std::move(result));
  PostToWorker([this, types, shared_result]() {
    if (!BuildDesktopSourcesList(types, false)) {
      PostResult([shared_result]() {
        shared_result->Error("Bad Arguments",
                             "Failed to update desktop sources");
      });
      return;
    }
    auto map = EncodableMap();
    map[EncodableValue("result")] = true;
    PostResult([shared_result, map]() {
      shared_result->Success(EncodableValue(map));
    });
  });
}

void FlutterScreenCapture::OnMediaSourceAdded(
    scoped_refptr<MediaSource> source) {
  EncodableMap info;
  info[EncodableValue("event")] = "desktopSourceAdded";
  info[EncodableValue("id")] = EncodableValue(source->id().std_string());
  info[EncodableValue("name")] =
      EncodableValue(SanitizeUtf8ForFlutter(source->name().std_string()));
  info[EncodableValue("type")] =
      EncodableValue(source->type() == kWindow ? "window" : "screen");
  // TODO "thumbnailSize"
  info[EncodableValue("thumbnailSize")] = EncodableMap{
      {EncodableValue("width"), EncodableValue(0)},
      {EncodableValue("height"), EncodableValue(0)},
  };
  base_->event_channel()->Success(EncodableValue(info));
}

void FlutterScreenCapture::OnMediaSourceRemoved(
    scoped_refptr<MediaSource> source) {
  EncodableMap info;
  info[EncodableValue("event")] = "desktopSourceRemoved";
  info[EncodableValue("id")] = EncodableValue(source->id().std_string());
  base_->event_channel()->Success(EncodableValue(info));
}

void FlutterScreenCapture::OnMediaSourceNameChanged(
    scoped_refptr<MediaSource> source) {
  EncodableMap info;
  info[EncodableValue("event")] = "desktopSourceNameChanged";
  info[EncodableValue("id")] = EncodableValue(source->id().std_string());
  info[EncodableValue("name")] =
      EncodableValue(SanitizeUtf8ForFlutter(source->name().std_string()));
  base_->event_channel()->Success(EncodableValue(info));
}

void FlutterScreenCapture::OnMediaSourceThumbnailChanged(
    scoped_refptr<MediaSource> source) {
  EncodableMap info;
  info[EncodableValue("event")] = "desktopSourceThumbnailChanged";
  info[EncodableValue("id")] = EncodableValue(source->id().std_string());
  info[EncodableValue("thumbnail")] =
      EncodableValue(source->thumbnail().std_vector());
  base_->event_channel()->Success(EncodableValue(info));
}

void FlutterScreenCapture::OnStart(scoped_refptr<RTCDesktopCapturer> capturer) {
}

void FlutterScreenCapture::OnPaused(
    scoped_refptr<RTCDesktopCapturer> capturer) {}

void FlutterScreenCapture::OnStop(scoped_refptr<RTCDesktopCapturer> capturer) {
  // This usually runs on the capturer's own thread; a track dispose can also
  // deliver it on the platform thread. Only the share that owns the loopback
  // session stops it; a newer getDisplayMedia may have replaced the session,
  // and that replacement has a different capturer.
  std::unique_ptr<LoopbackCapturer> stopped_loopback;
  {
    std::lock_guard<std::mutex> lock(loopback_mutex_);
    if (loopback_capturer_ && loopback_video_capturer_ == capturer.get()) {
      // Take the session out and release the lock before Stop() joins its
      // capture thread. That join can block indefinitely while the PulseAudio
      // sink is suspended, and holding the mutex across it would stall
      // GetDisplayMedia() or teardown on the platform thread.
      stopped_loopback = std::move(loopback_capturer_);
      loopback_audio_source_ = nullptr;
      loopback_video_capturer_ = nullptr;
    }
  }
  // `stopped_loopback` is destroyed (Stop()/join) outside the lock, at the end
  // of this function.

  // Mark the downscaler of this capturer for release. The processor itself is
  // detached and freed later on the platform thread: OnStop usually runs on the
  // capture thread (a track dispose can deliver it on the platform thread) and
  // the source is usually being destroyed here, so both RemoveProcessor() and a
  // free are unsafe from this point.
  {
    std::lock_guard<std::mutex> lock(scalers_mutex_);
    for (auto& scaler : scalers_) {
      if (scaler.capturer == capturer.get()) {
        scaler.stopped = true;
      }
    }
  }

  // The capturer is stopping, typically from its track source's destructor,
  // which is about to drop its own reference. Hand ours to the worker thread
  // so the final release, which joins the capturer's thread, happens there.
  scoped_refptr<RTCDesktopCapturer> retired;
  std::string ended_track_id;
  {
    std::lock_guard<std::mutex> lock(capturers_mutex_);
    ended_track_id = TakeDesktopCaptureTrackId(capturer.get());
    for (auto it = active_capturers_.begin(); it != active_capturers_.end();
         ++it) {
      if (it->get() == capturer.get()) {
        retired = *it;
        active_capturers_.erase(it);
        break;
      }
    }
  }
  if (retired.get()) {
    PostToWorker([retired]() mutable {
      ReleaseOnCurrentThread(std::move(retired));
    });
  }

  // Sent outside the lock above. The mapping is gone, so an error followed by
  // a stop still reports the end only once.
  NotifyDesktopCaptureEnded(ended_track_id);
}

void FlutterScreenCapture::OnError(scoped_refptr<RTCDesktopCapturer> capturer) {
  // The OS-side capture failed (for example the shared window was closed).
  // Report it to Dart once, but leave the capturer in `active_capturers_`:
  // OnStop is what hands it to the worker thread, and dropping our reference
  // here could release the capturer on its own capture thread.
  std::string ended_track_id;
  {
    std::lock_guard<std::mutex> lock(capturers_mutex_);
    ended_track_id = TakeDesktopCaptureTrackId(capturer.get());
  }
  NotifyDesktopCaptureEnded(ended_track_id);
}

void FlutterScreenCapture::GetDesktopSourceThumbnail(
    std::string source_id,
    int width,
    int height,
    std::unique_ptr<MethodResultProxy> result) {
  (void)width;
  (void)height;
  std::shared_ptr<MethodResultProxy> shared_result(std::move(result));
  PostToWorker([this, source_id, shared_result]() {
    scoped_refptr<MediaSource> source = FindSource(source_id);
    if (source.get() == nullptr) {
      PostResult([shared_result]() {
        shared_result->Error("Bad Arguments",
                             "Failed to get desktop source thumbnail");
      });
      return;
    }
    source->UpdateThumbnail();
    EncodableValue thumbnail(source->thumbnail().std_vector());
    PostResult(
        [shared_result, thumbnail]() { shared_result->Success(thumbnail); });
  });
}

void FlutterScreenCapture::GetDisplayMedia(
    const EncodableMap& constraints,
    std::unique_ptr<MethodResultProxy> result) {
  // Release the downscalers of screen shares that have already stopped, so a
  // start/stop/start loop does not accumulate processors. This runs on the
  // platform thread, where detaching from `video_sources_` is safe.
  ReleaseScalers(false);

  std::string source_id = "0";
  // DesktopType source_type = kScreen;
  double fps = 30.0;
  // Whether the OS cursor is composited into the captured frames, driven by the
  // getDisplayMedia "cursor" video constraint. Defaults to true so behaviour is
  // unchanged when the constraint is absent — that is libwebrtc's own default.
  bool show_cursor = true;
  // Requested upper bounds from video.mandatory, 0 meaning "not limited".
  // libwebrtc's desktop source ignores these, so they drive a plugin-side
  // downscaler (see I420Downscaler).
  int max_width = 0;
  int max_height = 0;

  const EncodableMap video = findMap(constraints, "video");
  if (video != EncodableMap()) {
    const EncodableMap deviceId = findMap(video, "deviceId");
    if (deviceId != EncodableMap()) {
      source_id = findString(deviceId, "exact");
      if (source_id.empty()) {
        result->Error("Bad Arguments", "Incorrect video->deviceId->exact");
        return;
      }
      if (source_id != "0") {
        // source_type = DesktopType::kWindow;
      }
    }
    const EncodableMap mandatory = findMap(video, "mandatory");
    if (mandatory != EncodableMap()) {
      double frameRate = findDouble(mandatory, "frameRate");
      if (frameRate != 0.0) {
        fps = frameRate;
      }
      max_width = ClampRequestedDimension(
          FindPositiveNumber(mandatory, "maxWidth"));
      max_height = ClampRequestedDimension(
          FindPositiveNumber(mandatory, "maxHeight"));
    }
    // Accept both the spec's string form ("always"/"never") and a plain bool.
    // Only an explicitly supplied constraint moves off the default, so callers
    // that pass no "cursor" key keep exactly the behaviour they have today.
    const std::string cursor = findString(video, "cursor");
    if (!cursor.empty()) {
      show_cursor = (cursor == "always");
    } else if (video.find(EncodableValue("cursor")) != video.end()) {
      show_cursor = findBoolean(video, "cursor");
    }
  }

  // A relay source is already a local track; no capture or loopback audio.
  if (FlutterEncodedRelay::IsEncodedRelaySourceId(source_id)) {
    base_->GetDisplayMediaFromEncodedRelay(source_id, constraints,
                                           std::move(result));
    return;
  }

  std::string uuid = base_->GenerateUUID();

  scoped_refptr<RTCMediaStream> stream =
      base_->factory_->CreateStream(uuid.c_str());

  EncodableMap params;
  params[EncodableValue("streamId")] = EncodableValue(uuid);

  // AUDIO

  bool capture_audio = false;
  std::string loopback_audio_track_id;
  {
    auto audio_it = constraints.find(EncodableValue("audio"));
    if (audio_it != constraints.end()) {
      if (TypeIs<bool>(audio_it->second)) {
        capture_audio = GetValue<bool>(audio_it->second);
      } else if (TypeIs<EncodableMap>(audio_it->second)) {
        capture_audio = true;
      }
    }
  }

  if (capture_audio) {
    // Serializes the session with OnStop(), which usually runs on the capture
    // thread. The lock is held across Start() so a concurrent OnStop() cannot
    // stop a session that is still being created. A slow Start() can delay that
    // capturer's shutdown, but it cannot deadlock: the capture path never waits
    // on this mutex.
    std::lock_guard<std::mutex> loopback_lock(loopback_mutex_);

    // Stop any previous loopback session before starting a new one.
    if (loopback_capturer_) {
      StopLoopbackLocked();
    }

    // Disable all audio processing for loopback capture.  Echo cancellation,
    // AGC, and noise suppression are designed for microphone input; applied to
    // system audio they treat the captured content as echo/noise and destroy it.
    RTCAudioOptions loopback_opts;
    loopback_opts.echo_cancellation = false;
    loopback_opts.auto_gain_control = false;
    loopback_opts.noise_suppression = false;
    const std::string loopback_source_label =
      "screen_loopback_input_" + base_->GenerateUUID();
    loopback_audio_source_ = base_->factory_->CreateAudioSource(
      loopback_source_label.c_str(), RTCAudioSource::SourceType::kCustom,
        loopback_opts);

    std::string audio_uuid = base_->GenerateUUID();
    scoped_refptr<RTCAudioTrack> audio_track =
        base_->factory_->CreateAudioTrack(loopback_audio_source_,
                                          audio_uuid.c_str());

    loopback_capturer_ = CreateLoopbackCapturer(source_id);

    if (loopback_capturer_ && loopback_capturer_->Start(loopback_audio_source_)) {
      EncodableMap audio_info;
      audio_info[EncodableValue("id")] =
          EncodableValue(audio_track->id().std_string());
      audio_info[EncodableValue("label")] =
          EncodableValue(audio_track->id().std_string());
      audio_info[EncodableValue("kind")] =
          EncodableValue(audio_track->kind().std_string());
      audio_info[EncodableValue("enabled")] =
          EncodableValue(audio_track->enabled());

      EncodableList audioTracks;
      audioTracks.push_back(EncodableValue(audio_info));
      params[EncodableValue("audioTracks")] = EncodableValue(audioTracks);

      stream->AddTrack(audio_track);
      base_->local_tracks_[audio_track->id().std_string()] = audio_track;
      loopback_audio_track_id = audio_track->id().std_string();
    } else {
      // Loopback init failed or not supported — continue without audio.
      StopLoopbackLocked();
      params[EncodableValue("audioTracks")] = EncodableValue(EncodableList());
    }
  } else {
    params[EncodableValue("audioTracks")] = EncodableValue(EncodableList());
  }

  // The loopback session starts before the video source is known. If the video
  // setup below fails, undo only what this call started: drop its audio track
  // from the local registry and, when this call requested audio, stop the
  // loopback session. A video-only call leaves an existing share's loopback
  // untouched.
  auto abandon_loopback = [this, capture_audio, &loopback_audio_track_id]() {
    if (!loopback_audio_track_id.empty()) {
      base_->RemoveMediaTrackForId(loopback_audio_track_id);
      loopback_audio_track_id.clear();
    }
    if (capture_audio) {
      StopLoopback();
    }
  };

  // VIDEO

  EncodableMap video_constraints;
  auto it = constraints.find(EncodableValue("video"));
  if (it != constraints.end() && TypeIs<EncodableMap>(it->second)) {
    video_constraints = GetValue<EncodableMap>(it->second);
  }

  scoped_refptr<MediaSource> source = FindSource(source_id);

#ifdef __linux__
  // On Wayland, xdg-desktop-portal handles screen/window selection when the
  // capturer starts. Creating a desktop media list first would open a second
  // redundant portal dialog before CreateDesktopCapturer() opens the real one.
  if (!source.get() && source_id == "0" && IsRunningUnderWayland()) {
    source = scoped_refptr<MediaSource>(new WaylandPortalMediaSource());
  }
  // If the caller didn't specify a source (source_id == "0"), fall back to
  // the first available screen. When a specific source_id was requested but
  // isn't in the (possibly stale) cached list, rebuild the list and retry
  // the match instead of silently capturing the wrong source.
  // This fallback builds the list on the platform thread. That is safe on
  // Linux, where enumerating windows does not wait on their message loops.
  {
    auto sources = SourcesSnapshot();
    if (!source.get() && !sources.empty() && source_id == "0") {
      source = sources.front();
    }
  }
  if (!source.get()) {
    EncodableList types;
    types.push_back(EncodableValue(std::string("screen")));
    BuildDesktopSourcesList(types, true);
    source = FindSource(source_id);
    auto sources = SourcesSnapshot();
    if (!source.get() && !sources.empty() && source_id == "0") {
      source = sources.front();
    }
  }
#endif

  if (!source.get()) {
    abandon_loopback();
    result->Error("Bad Arguments", "source not found!");
    return;
  }

  scoped_refptr<RTCDesktopCapturer> desktop_capturer =
      base_->desktop_device_->CreateDesktopCapturer(source, show_cursor);

  if (!desktop_capturer.get()) {
    abandon_loopback();
    result->Error("Bad Arguments", "CreateDesktopCapturer failed!");
    return;
  }

  if (capture_audio) {
    std::lock_guard<std::mutex> lock(loopback_mutex_);
    if (loopback_capturer_) {
      // Remember which share owns the loopback session. A later
      // getDisplayMedia replaces the session, so the replaced share's OnStop()
      // must not stop the replacement's capture. A share without audio leaves
      // the current owner alone.
      loopback_video_capturer_ = desktop_capturer.get();
    }
  }

  desktop_capturer->RegisterDesktopCapturerObserver(observer_proxy_);
  {
    std::lock_guard<std::mutex> lock(capturers_mutex_);
    active_capturers_.push_back(desktop_capturer);
  }

  const char* video_source_label = "screen_capture_input";

  scoped_refptr<RTCVideoSource> video_source =
      base_->factory_->CreateDesktopSource(
          desktop_capturer, video_source_label,
          base_->ParseMediaConstraints(video_constraints));

  // TODO: RTCVideoSource -> RTCVideoTrack

  scoped_refptr<RTCVideoTrack> track =
      base_->factory_->CreateVideoTrack(video_source, uuid.c_str());

  // Remember which track this capturer feeds, so OnStop/OnError can tell Dart
  // that the OS-side capture ended. The raw capturer pointer is the key; see
  // desktop_capture_tracks_.
  {
    std::lock_guard<std::mutex> lock(capturers_mutex_);
    desktop_capture_tracks_[desktop_capturer.get()] =
        track->id().std_string();
  }

  EncodableList videoTracks;
  EncodableMap info;
  info[EncodableValue("id")] = EncodableValue(track->id().std_string());
  info[EncodableValue("label")] = EncodableValue(track->id().std_string());
  info[EncodableValue("kind")] = EncodableValue(track->kind().std_string());
  info[EncodableValue("enabled")] = EncodableValue(track->enabled());
  videoTracks.push_back(EncodableValue(info));
  params[EncodableValue("videoTracks")] = EncodableValue(videoTracks);

  stream->AddTrack(track);

  base_->local_tracks_[track->id().std_string()] = track;
  base_->video_sources_[track->id().std_string()] = {video_source};

  // Apply the requested maxWidth/maxHeight. Whether the source actually
  // exceeds them is only known per frame, so the processor is attached (and
  // passes frames through when they already fit) whenever a limit was given.
  // Registering it through the base also makes the track dispose path detach
  // it before the source can be destroyed; see ReleaseScalers().
  if (max_width > 0 || max_height > 0) {
    std::shared_ptr<RTCVideoProcessor> processor =
        std::make_shared<I420Downscaler>(max_width, max_height);
    if (base_->AddVideoProcessor(track->id().std_string(), processor.get())) {
      std::lock_guard<std::mutex> lock(scalers_mutex_);
      scalers_.push_back(ScreenShareScaler{desktop_capturer.get(),
                                           track->id().std_string(), processor,
                                           false});
    }
  }

  base_->local_streams_[uuid] = stream;

  desktop_capturer->Start(uint32_t(fps));

  result->Success(EncodableValue(params));
}

}  // namespace flutter_webrtc_plugin
