#ifndef FLUTTER_SCRREN_CAPTURE_HXX
#define FLUTTER_SCRREN_CAPTURE_HXX

#include "flutter_common.h"
#include "flutter_webrtc_base.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "loopback_capturer.h"
#include "rtc_audio_source.h"
#include "rtc_audio_track.h"
#include "rtc_desktop_capturer.h"
#include "rtc_desktop_media_list.h"
#include "rtc_video_processor.h"

namespace flutter_webrtc_plugin {

class FlutterScreenCapture : public MediaListObserver,
                             public DesktopCapturerObserver {
 public:
  FlutterScreenCapture(FlutterWebRTCBase* base);
  virtual ~FlutterScreenCapture();

  void GetDisplayMedia(const EncodableMap& constraints,
                       std::unique_ptr<MethodResultProxy> result);

  void GetDesktopSources(const EncodableList& types,
                         std::unique_ptr<MethodResultProxy> result);

  void UpdateDesktopSources(const EncodableList& types,
                            std::unique_ptr<MethodResultProxy> result);

  void GetDesktopSourceThumbnail(std::string source_id,
                                 int width,
                                 int height,
                                 std::unique_ptr<MethodResultProxy> result);

 protected:
  void OnMediaSourceAdded(scoped_refptr<MediaSource> source) override;

  void OnMediaSourceRemoved(scoped_refptr<MediaSource> source) override;

  void OnMediaSourceNameChanged(scoped_refptr<MediaSource> source) override;

  void OnMediaSourceThumbnailChanged(
      scoped_refptr<MediaSource> source) override;

  void OnStart(scoped_refptr<RTCDesktopCapturer> capturer) override;

  void OnPaused(scoped_refptr<RTCDesktopCapturer> capturer) override;

  void OnStop(scoped_refptr<RTCDesktopCapturer> capturer) override;

  void OnError(scoped_refptr<RTCDesktopCapturer> capturer) override;

 private:
  class ObserverProxy;

  bool BuildDesktopSourcesList(const EncodableList& types, bool force_reload);

  // Copies of `sources_` and a lookup in it, taken under `sources_mutex_`.
  std::vector<scoped_refptr<MediaSource>> SourcesSnapshot();
  scoped_refptr<MediaSource> FindSource(const std::string& source_id);

  // Runs `task` on `worker_thread_`, in order with the other queued tasks.
  void PostToWorker(std::function<void()> task);
  void WorkerLoop();
  void StopWorker();

  // Answers a method call on the platform thread. The Windows plugin hands
  // over results without a task runner, so a result must not be completed
  // from the worker thread directly.
  void PostResult(std::function<void()> reply);

  // Stops the loopback capturer (if any) and releases the audio source it was
  // fed from. Idempotent: both Stop() implementations tolerate being called
  // twice, and a null capturer is a no-op. Takes `loopback_mutex_`, so it can
  // be called from any thread.
  void StopLoopback();

  // The body of StopLoopback(). The caller must hold `loopback_mutex_`.
  void StopLoopbackLocked();

  // A downscaler attached to a screen-share track.
  //
  // The source holds a raw pointer to `processor`, so the processor must stay
  // alive until RemoveProcessor() has returned. It is registered with
  // `FlutterWebRTCBase::AddVideoProcessor`, which makes the track dispose path
  // (RemoveVideoSourceForId) detach it while the source is still alive. The
  // entry is marked `stopped` from OnStop, and detach/free happens later on the
  // platform thread in ReleaseScalers(): OnStop usually runs on the capture
  // thread (a track dispose can also deliver it on the platform thread) and the
  // source is usually being destroyed at that point, so it is not safe to touch
  // the source (or the processor) from there. ReleaseScalers() runs on the next
  // getDisplayMedia and on teardown. Entries whose OnStop never arrives (for
  // example, a peer connection sender keeps the source alive) stay until
  // teardown; they are detached then, and cost only the small processor object.
  struct ScreenShareScaler {
    // Identity of the capturer, compared as a raw pointer. Holding a reference
    // would keep the capturer (and its capture thread) alive, which would
    // suppress the OnStop() notification used to mark this entry stopped.
    RTCDesktopCapturer* capturer = nullptr;
    std::string track_id;
    std::shared_ptr<RTCVideoProcessor> processor;
    bool stopped = false;
  };

  // Detaches and frees scalers whose capture has stopped, or all of them when
  // `include_running` is set (plugin teardown). Must run on the platform
  // thread: it calls into the shared `video_sources_` registry and
  // RemoveProcessor() waits for a frame in flight. Removal is safe whether or
  // not the track was already disposed: a disposed track was detached by
  // RemoveVideoSourceForId before its source could be destroyed, and a live
  // entry is detached here.
  void ReleaseScalers(bool include_running);

  // Removes `capturer` from `desktop_capture_tracks_` and returns the track id
  // it was feeding, or an empty string when there is no entry. The caller must
  // hold `capturers_mutex_`, which also guards `active_capturers_`.
  std::string TakeDesktopCaptureTrackId(RTCDesktopCapturer* capturer);

  // Sends {"event": "onDesktopCaptureEnded", "trackId": ...} to Dart. No-op
  // when `track_id` is empty or the plugin is being torn down.
  //
  // The event means "the native desktop capturer stopped". It can therefore
  // fire for an app-initiated stop (track.dispose()/stream.dispose()) as well
  // as for an OS-side end (for example the shared window closing), so callers
  // must treat it idempotently. It may not fire at all when a peer connection
  // sender keeps the source alive after the app disposes its stream.
  void NotifyDesktopCaptureEnded(const std::string& track_id);

  FlutterWebRTCBase* base_;

  // Set when teardown starts. Worker tasks no longer reply after that.
  std::atomic<bool> closing_{false};

  // What libwebrtc holds as the media list and capturer observer, in place of
  // `this`. libwebrtc keeps raw observer pointers and may call them after
  // this object is gone, so the proxy is never freed. See ObserverProxy.
  ObserverProxy* observer_proxy_;

  // Building the source list blocks the calling thread until libwebrtc has
  // enumerated every window. On Windows that enumeration skips windows whose
  // message loop does not answer within 50 ms, and reads window titles with
  // GetWindowText, which waits on the owning thread. If the calling thread
  // were the platform thread, which runs the message loop of the host app's
  // own windows, those windows would always be skipped (or the call would
  // deadlock). So getDesktopSources, updateDesktopSources and
  // getDesktopSourceThumbnail run on this worker thread instead, one at a
  // time, and the platform thread never waits on it.
  std::thread worker_thread_;
  std::mutex worker_mutex_;
  std::condition_variable worker_cv_;
  std::deque<std::function<void()>> worker_tasks_;
  bool worker_stopping_ = false;
  std::atomic<bool> worker_exited_{false};

  // Serializes BuildDesktopSourcesList, which owns `medialist_` and the
  // libwebrtc media lists. Never taken on the platform thread on Windows.
  std::mutex build_mutex_;
  std::map<DesktopType, scoped_refptr<RTCDesktopMediaList>> medialist_;

  // The last built source list. Held only briefly, never while enumerating,
  // so the platform thread can take it without waiting on the enumeration.
  std::mutex sources_mutex_;
  std::vector<scoped_refptr<MediaSource>> sources_;

  // Capturers started by GetDisplayMedia, kept so the last reference to each
  // one is dropped on the worker thread. Dropping it joins the capturer's
  // thread, which may be inside PrintWindow on a window owned by this
  // process. If that join ran on the platform thread, or on a thread the
  // platform thread is blocked on, it could deadlock.
  std::mutex capturers_mutex_;
  std::vector<scoped_refptr<RTCDesktopCapturer>> active_capturers_;

  // Track ids of the video tracks created by GetDisplayMedia, keyed by the
  // capturer that feeds them. The key is a raw pointer compared by value:
  // holding a reference would keep the capturer (and its capture thread)
  // alive, which would suppress the OnStop()/OnError() used to report the end
  // to Dart. Guarded by `capturers_mutex_`.
  std::map<RTCDesktopCapturer*, std::string> desktop_capture_tracks_;

  // Loopback audio capturer active during a screen-share session.
  // Null when not capturing or on platforms without loopback support.
  std::unique_ptr<LoopbackCapturer> loopback_capturer_;
  // The custom audio source fed by the loopback capturer.
  scoped_refptr<RTCAudioSource> loopback_audio_source_;
  // The capturer whose screen share owns the loopback session above, compared
  // as a raw pointer so this does not keep it alive. Null when no loopback is
  // running. A second getDisplayMedia replaces the session, and the OnStop()
  // of the replaced share must not stop the replacement's capture.
  RTCDesktopCapturer* loopback_video_capturer_ = nullptr;
  // Serializes the loopback session state, which getDisplayMedia() (platform
  // thread) and OnStop() (usually the capture thread) both change. Without it a
  // share stopping while the next one starts could Stop() and free the same
  // capturer twice.
  std::mutex loopback_mutex_;

  // Downscalers of the running screen shares. Guarded by `scalers_mutex_`
  // because OnStop() (usually the capture thread) marks entries while
  // getDisplayMedia (platform thread) adds and releases them.
  std::mutex scalers_mutex_;
  std::vector<ScreenShareScaler> scalers_;
};

}  // namespace flutter_webrtc_plugin

#endif  // FLUTTER_SCRREN_CAPTURE_HXX