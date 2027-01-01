import 'dart:async';

import 'package:webrtc_interface/webrtc_interface.dart';

import '../encoded_relay.dart';

/// Web stub. The encoded relay is a Linux x64 desktop feature and the native
/// implementation depends on dart:io, so web builds only see this class.
class EncodedRelay {
  static Future<bool> isSupported() async => false;

  static Future<void> setPassthroughEnabled(bool enabled) async {
    throw UnsupportedError('EncodedRelay is not supported on the web');
  }

  static Future<EncodedRelay> create(
    RTCPeerConnection pc,
    RTCRtpReceiver receiver, {
    RTCRtpReceiver? audioReceiver,
    bool previewEnabled = false,
  }) async {
    throw UnsupportedError('EncodedRelay is not supported on the web');
  }

  String get id =>
      throw UnsupportedError('EncodedRelay is not supported on the web');

  String get displaySourceId => 'whip-relay:$id';

  Stream<EncodedRelayEvent> get events =>
      const Stream<EncodedRelayEvent>.empty();

  Future<EncodedRelayStats> getStats() async {
    throw UnsupportedError('EncodedRelay is not supported on the web');
  }

  Future<void> requestKeyFrame() async {
    throw UnsupportedError('EncodedRelay is not supported on the web');
  }

  bool get previewEnabled =>
      throw UnsupportedError('EncodedRelay is not supported on the web');

  Future<void> setPreviewEnabled(bool enabled) async {
    throw UnsupportedError('EncodedRelay is not supported on the web');
  }

  Future<void> dispose() async {}
}
