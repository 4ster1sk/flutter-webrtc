#ifndef FLUTTER_WEBRTC_BASE_HXX
#define FLUTTER_WEBRTC_BASE_HXX

#include "flutter_common.h"

#include <string.h>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <vector>

#include "libwebrtc.h"

#include "rtc_audio_device.h"
#include "rtc_audio_processing.h"
#include "rtc_desktop_device.h"
#include "rtc_dtmf_sender.h"
#include "rtc_frame_cryptor.h"
#include "rtc_media_stream.h"
#include "rtc_media_track.h"
#include "rtc_mediaconstraints.h"
#include "rtc_peerconnection.h"
#include "rtc_peerconnection_factory.h"
#include "rtc_video_device.h"
#include "rtc_video_processor.h"
#include "rtc_video_source.h"

namespace flutter_webrtc_plugin {

using namespace libwebrtc;

class FlutterVideoRenderer;
class FlutterRTCDataChannelObserver;
class FlutterPeerConnectionObserver;
class RemoteAudioRnnoiseEngine;
class FlutterEncodedRelay;

class FlutterWebRTCBase {
 public:
  friend class FlutterMediaStream;
  friend class FlutterPeerConnection;
  friend class FlutterVideoRendererManager;
  friend class FlutterDataChannel;
  friend class FlutterPeerConnectionObserver;
  friend class FlutterScreenCapture;
  friend class FlutterFrameCryptor;
  friend class FlutterEncodedRelay;
  friend class FlutterDataPacketCryptor;
  enum ParseConstraintType { kMandatory, kOptional };

 public:
  FlutterWebRTCBase(BinaryMessenger* messenger,
                    TextureRegistrar* textures,
                    TaskRunner* task_runner);
  ~FlutterWebRTCBase();

  // Initializes WebRTC and creates the peer connection factory the first time
  // it is needed, applying the process global field trials that the
  // `initialize()` options ask for. Field trials are read when the factory is
  // created, so only the first call decides them; later calls are no-ops.
  // `extra_field_trials` carries raw trial strings ("Key/params/" form) from
  // the `fieldTrials` initialize() option, appended after the named options.
  void EnsureWebRTCInitialized(
      bool enable_warp = false, bool zero_playout_delay = false,
      const std::vector<std::string>& extra_field_trials = std::vector<std::string>());

  virtual scoped_refptr<RTCAudioProcessing> audio_processing() {
    EnsureWebRTCInitialized();
    return audio_processing_;
  }

  virtual scoped_refptr<RTCMediaTrack> MediaTrackForId(const std::string& id);

  // Runs `processor` on every frame of the local video track `track_id`
  // before the frame is encoded or rendered. This is the desktop counterpart
  // of Android's LocalVideoTrack.addProcessor and Darwin's addProcessing, and
  // works for camera and screen capture tracks. Returns false if `track_id`
  // is not a local video track created by this plugin.
  //
  // Call both methods on the platform thread. The caller owns `processor`.
  // Remove it before the track is disposed and before freeing it, and free it
  // only after RemoveVideoProcessor() returns, since removal waits for a
  // frame that is being processed. If the track is disposed first, the
  // dispose removes any processor still attached and RemoveVideoProcessor()
  // returns false from then on.
  //
  // These are virtual so that other plugins can call them through
  // FlutterWebRTCPluginSharedInstance() (Windows, eLinux) or
  // flutter_webrtc_plugin_get_shared_instance() (Linux) without linking to
  // them.
  virtual bool AddVideoProcessor(const std::string& track_id,
                                 RTCVideoProcessor* processor);

  virtual bool RemoveVideoProcessor(const std::string& track_id,
                                    RTCVideoProcessor* processor);

  std::string GenerateUUID();

  RTCPeerConnection* PeerConnectionForId(const std::string& id);

  // `peerConnectionDispose` keeps the map entry for a later
  // `peerConnectionClose`, but the native connection is already released:
  // disposed ids resolve to nullptr, which the handlers report as an error.
  // peerConnectionClose checks this marker so it can still clean up the id.
  bool IsPeerConnectionDisposed(const std::string& id) const;
  void MarkPeerConnectionDisposed(const std::string& id);

  void RemovePeerConnectionForId(const std::string& id);

  void RemoveMediaTrackForId(const std::string& id);

  FlutterPeerConnectionObserver* PeerConnectionObserversForId(
      const std::string& id);

  void RemovePeerConnectionObserversForId(const std::string& id);

  scoped_refptr<RTCMediaStream> MediaStreamForId(
      const std::string& id,
      std::string ownerTag = std::string());

  void RemoveStreamForId(const std::string& id);

  bool ParseConstraints(const EncodableMap& constraints,
                        RTCConfiguration* configuration);

  scoped_refptr<RTCMediaConstraints> ParseMediaConstraints(
      const EncodableMap& constraints,
      RTCConfiguration* configuration = nullptr);

  bool ParseRTCConfiguration(const EncodableMap& map,
                             RTCConfiguration& configuration);

  scoped_refptr<RTCMediaTrack> MediaTracksForId(const std::string& id);

  void RemoveTracksForId(const std::string& id);

  EventChannelProxy* event_channel();

  libwebrtc::scoped_refptr<libwebrtc::RTCRtpSender> GetRtpSenderById(
      RTCPeerConnection* pc,
      std::string id);

  libwebrtc::scoped_refptr<libwebrtc::RTCRtpReceiver> GetRtpReceiverById(
      RTCPeerConnection* pc,
      std::string id);

  libwebrtc::scoped_refptr<libwebrtc::KeyProvider> GetKeyProviderForId(
      const std::string& keyProviderId);

  // Handles a getDisplayMedia request whose source id names an encoded relay
  // ("whip-relay:<id>"). The desktop builds override this through
  // FlutterEncodedRelay; the default reports that the feature is unavailable.
  virtual void GetDisplayMediaFromEncodedRelay(
      const std::string& source_id,
      const EncodableMap& constraints,
      std::unique_ptr<MethodResultProxy> result);

  // Called before a peer connection is closed or disposed, so per-connection
  // state such as encoded relays can be torn down while the connection still
  // exists.
  virtual void OnPeerConnectionClosed(const std::string& peer_connection_id) {}

  RemoteAudioRnnoiseEngine* remote_audio_rnnoise() {
    return remote_audio_rnnoise_.get();
  }

 private:
  void ParseConstraints(const EncodableMap& src,
                        scoped_refptr<RTCMediaConstraints> mediaConstraints,
                        ParseConstraintType type = kMandatory,
                        RTCConfiguration* configuration = nullptr);

  bool CreateIceServers(const EncodableList& iceServersArray,
                        IceServer* ice_servers);

  // Detaches the processors of a local video track and forgets its source.
  void RemoveVideoSourceForId(const std::string& track_id);

  struct LocalVideoSource {
    scoped_refptr<RTCVideoSource> source;
    std::vector<RTCVideoProcessor*> processors;
  };

 protected:
  bool webrtc_initialized_ = false;
  // Whether `enableWARP` was requested; peer connections created afterwards
  // default to DSCP marking. See EnsureWebRTCInitialized().
  bool warp_enabled_ = false;
  scoped_refptr<RTCPeerConnectionFactory> factory_;
  scoped_refptr<RTCAudioDevice> audio_device_;
  scoped_refptr<RTCVideoDevice> video_device_;
  scoped_refptr<RTCDesktopDevice> desktop_device_;
  scoped_refptr<RTCAudioProcessing> audio_processing_;

  std::map<std::string, scoped_refptr<libwebrtc::KeyProvider>> key_providers_;
  std::map<std::string, scoped_refptr<RTCPeerConnection>> peerconnections_;
  // Ids whose peer connection was disposed (see MarkPeerConnectionDisposed()).
  std::set<std::string> disposed_peer_connections_;
  std::map<std::string, scoped_refptr<RTCMediaStream>> local_streams_;
  std::map<std::string, scoped_refptr<RTCMediaTrack>> local_tracks_;
  std::map<std::string, scoped_refptr<RTCVideoCapturer>> video_capturers_;
  // Sources of the local video tracks in `local_tracks_`, keyed by track id.
  std::map<std::string, LocalVideoSource> video_sources_;
  std::map<int64_t, std::shared_ptr<FlutterVideoRenderer>> renders_;
  std::map<std::string, std::shared_ptr<FlutterRTCDataChannelObserver>>
      data_channel_observers_;
  std::map<std::string, std::shared_ptr<FlutterPeerConnectionObserver>>
      peerconnection_observers_;
  std::unique_ptr<RemoteAudioRnnoiseEngine> remote_audio_rnnoise_;
  mutable std::mutex mutex_;

  void lock() { mutex_.lock(); }
  void unlock() { mutex_.unlock(); }

 protected:
  BinaryMessenger* messenger_;
  TaskRunner* task_runner_;
  TextureRegistrar* textures_;
  std::unique_ptr<EventChannelProxy> event_channel_;
};

}  // namespace flutter_webrtc_plugin

#endif  // !FLUTTER_WEBRTC_BASE_HXX
