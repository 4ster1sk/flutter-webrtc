#ifndef FLUTTER_WEBRTC_ENCODED_RELAY_HXX
#define FLUTTER_WEBRTC_ENCODED_RELAY_HXX

#include "flutter_common.h"
#include "flutter_webrtc_base.h"

#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace flutter_webrtc_plugin {

// Forwards an already encoded H.264 stream from an RTCRtpReceiver to a local
// video source without decoding it, and optionally forwards an Opus stream
// from an audio receiver to a local audio source. The receiver side
// needs the encoded-frame observers from the libwebrtc-wrapper
// whip-relay-poc branch, the source side needs RTCVideoFrame::CreateEncoded,
// and the audio side needs the carrier helpers in
// include/rtc_passthrough_audio.h. encodedRelaySetPassthroughEnabled calls
// libwebrtc::SetEncodedRelayPassthroughEnabled() from
// include/rtc_encoded_relay_control.h when the build defines
// FLUTTER_WEBRTC_HAS_PASSTHROUGH_TOGGLE (CMake probes for that header). With an
// older wrapper artifact the method succeeds as a documented no-op.
//
// The implementation is compiled only when FLUTTER_WEBRTC_ENCODED_RELAY is
// defined. Without it the class still exists so FlutterWebRTC can dispatch
// encodedRelayIsSupported (which returns false) and report a clear error for
// the other methods.
//
// encodedRelaySetPreviewEnabled also feeds the frames to the receiver's own
// decoder, so its remote media track can render while the relay forwards.
class FlutterEncodedRelay {
 public:
  explicit FlutterEncodedRelay(FlutterWebRTCBase* base);
  ~FlutterEncodedRelay();

  FlutterEncodedRelay(const FlutterEncodedRelay&) = delete;
  FlutterEncodedRelay& operator=(const FlutterEncodedRelay&) = delete;

  // Source ids of relay-backed screen shares look like
  // "whip-relay:<relay id>".
  static bool IsEncodedRelaySourceId(const std::string& source_id) {
    return source_id.rfind("whip-relay:", 0) == 0;
  }

  // Returns true when this class handled the method call. On a miss the
  // caller still owns `result` (the same contract as the frame cryptor
  // dispatcher).
  bool HandleEncodedRelayMethodCall(
      const MethodCallProxy& method_call,
      std::unique_ptr<MethodResultProxy> result,
      std::unique_ptr<MethodResultProxy>* out_result);

  // Same result shape as the regular getDisplayMedia. Only the source id is
  // honored; cursor/maxWidth/maxHeight are ignored (passthrough cannot scale).
  void GetDisplayMediaFromEncodedRelay(
      const std::string& source_id,
      const EncodableMap& constraints,
      std::unique_ptr<MethodResultProxy> result);

  void DisposeEncodedRelaysForPeerConnection(
      const std::string& peer_connection_id);

 private:
  struct RelayState;

  bool IsSupported() const;

  void CreateEncodedRelay(const EncodableMap& params,
                          std::unique_ptr<MethodResultProxy> result);
  // Named away from GetStats: FlutterWebRTC inherits this class alongside
  // FlutterPeerConnection, whose own GetStats makes an unqualified call
  // ambiguous in flutter_webrtc.cc.
  void EncodedRelayGetStats(const EncodableMap& params,
                            std::unique_ptr<MethodResultProxy> result);
  void RequestKeyFrame(const EncodableMap& params,
                       std::unique_ptr<MethodResultProxy> result);
  // Named away from any helper of the same shape.
  void SetPreviewEnabledMethod(const EncodableMap& params,
                               std::unique_ptr<MethodResultProxy> result);
  // Process-global switch for the libwebrtc passthrough encoder factories.
  void SetPassthroughEnabledMethod(const EncodableMap& params,
                                   std::unique_ptr<MethodResultProxy> result);
  void DisposeRelayMethod(const EncodableMap& params,
                          std::unique_ptr<MethodResultProxy> result);

  // Removes `relay_id` from the map and detaches it from the receiver. When
  // `notify` is true, sends "ended" on the relay event channel and ends the
  // tracks created from its source.
  void DisposeRelay(const std::string& relay_id, bool notify);
  void DisposeAll();

  // base_ is referenced only from the FLUTTER_WEBRTC_ENCODED_RELAY methods.
  // The members must stay declared in both builds so the class layout matches
  // across targets; maybe_unused keeps clang's -Wunused-private-field quiet
  // for the stub build (embedded targets ship the option off).
  [[maybe_unused]] FlutterWebRTCBase* base_;
  std::mutex mutex_;
  std::map<std::string, std::shared_ptr<RelayState>> relays_;
};

}  // namespace flutter_webrtc_plugin

#endif  // FLUTTER_WEBRTC_ENCODED_RELAY_HXX
