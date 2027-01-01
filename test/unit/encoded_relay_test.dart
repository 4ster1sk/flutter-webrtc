import 'package:flutter/foundation.dart';
import 'package:flutter/services.dart';

import 'package:flutter_test/flutter_test.dart';
import 'package:webrtc_interface/webrtc_interface.dart';

import 'package:flutter_webrtc/src/encoded_relay.dart';
import 'package:flutter_webrtc/src/native/encoded_relay_impl.dart';
import 'package:flutter_webrtc/src/native/media_stream_track_impl.dart';
import 'package:flutter_webrtc/src/native/rtc_peerconnection_impl.dart';
import 'package:flutter_webrtc/src/native/rtc_rtp_receiver_impl.dart';
import 'package:flutter_webrtc/src/web/encoded_relay_impl.dart' as web;

const _peerConnectionId = 'pc-relay-test';
const _receiverId = 'receiver-relay-test';
const _relayId = 'relay-test';

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  final methodChannel = MethodChannel('FlutterWebRTC.Method');
  final peerConnectionEventChannel = MethodChannel(
    'FlutterWebRTC/peerConnectionEvent$_peerConnectionId',
  );
  final relayEventChannel = MethodChannel(
    'FlutterWebRTC/encodedRelayEvent$_relayId',
  );

  final calls = <String>[];
  Map<dynamic, dynamic>? createArguments;
  Map<dynamic, dynamic>? statsArguments;
  Map<dynamic, dynamic>? keyFrameArguments;
  Map<dynamic, dynamic>? previewArguments;
  Map<dynamic, dynamic>? passthroughArguments;
  Map<dynamic, dynamic>? disposeArguments;
  bool supported = true;
  bool failSupportCheck = false;
  bool failSetPreview = false;
  bool failSetPassthrough = false;
  Map<String, dynamic> stats = <String, dynamic>{
    'frames': 10,
    'keyFrames': 1,
    'dropped': 2,
    'width': 1920,
    'height': 1080,
    'codec': 'h264',
    'audioPackets': 7,
    'audioDropped': 3,
  };

  setUp(() {
    calls.clear();
    createArguments = null;
    statsArguments = null;
    keyFrameArguments = null;
    previewArguments = null;
    passthroughArguments = null;
    disposeArguments = null;
    supported = true;
    failSupportCheck = false;
    failSetPreview = false;
    failSetPassthrough = false;

    methodChannel.setMockMethodCallHandler((MethodCall methodCall) async {
      calls.add(methodCall.method);
      final arguments = methodCall.arguments;
      switch (methodCall.method) {
        case 'initialize':
          return null;
        case 'encodedRelayIsSupported':
          if (failSupportCheck) {
            throw PlatformException(code: 'error', message: 'unsupported');
          }
          return supported;
        case 'createEncodedRelay':
          createArguments = arguments as Map<dynamic, dynamic>;
          return <String, dynamic>{'relayId': _relayId};
        case 'encodedRelayGetStats':
          statsArguments = arguments as Map<dynamic, dynamic>;
          return stats;
        case 'encodedRelayRequestKeyFrame':
          keyFrameArguments = arguments as Map<dynamic, dynamic>;
          return null;
        case 'encodedRelaySetPreviewEnabled':
          if (failSetPreview) {
            throw PlatformException(
              code: 'encodedRelaySetPreviewEnabledFailed',
              message: 'relay is null',
            );
          }
          previewArguments = arguments as Map<dynamic, dynamic>;
          return null;
        case 'encodedRelaySetPassthroughEnabled':
          if (failSetPassthrough) {
            throw PlatformException(
              code: 'encodedRelaySetPassthroughEnabledFailed',
              message: 'enabled must be a bool',
            );
          }
          passthroughArguments = arguments as Map<dynamic, dynamic>;
          return null;
        case 'disposeEncodedRelay':
          disposeArguments = arguments as Map<dynamic, dynamic>;
          return null;
        default:
          return null;
      }
    });
    peerConnectionEventChannel.setMockMethodCallHandler(
      (MethodCall methodCall) async => null,
    );
    relayEventChannel.setMockMethodCallHandler((MethodCall methodCall) async {
      calls.add('relayEvent:${methodCall.method}');
      return null;
    });
  });

  tearDown(() {
    methodChannel.setMockMethodCallHandler(null);
    peerConnectionEventChannel.setMockMethodCallHandler(null);
    relayEventChannel.setMockMethodCallHandler(null);
  });

  RTCPeerConnectionNative newPeerConnection() =>
      RTCPeerConnectionNative(_peerConnectionId, <String, dynamic>{});

  RTCRtpReceiverNative newReceiver({
    String kind = 'video',
    String id = _receiverId,
  }) {
    final track = MediaStreamTrackNative(
      'track',
      kind,
      kind,
      true,
      _peerConnectionId,
    );
    final parameters = RTCRtpParameters.fromMap(<String, dynamic>{
      'transactionId': '',
      'rtcp': <String, dynamic>{'cname': '', 'reducedSize': false},
      'headerExtensions': <dynamic>[],
      'encodings': <dynamic>[],
      'codecs': <dynamic>[],
      'degradationPreference': 'balanced',
    });
    return RTCRtpReceiverNative(
      id,
      track,
      parameters,
      _peerConnectionId,
    );
  }

  Future<EncodedRelay> createRelay() async {
    final relay = await EncodedRelay.create(newPeerConnection(), newReceiver());
    // Let the event channel subscription reach the platform side.
    await Future<void>.delayed(Duration.zero);
    return relay;
  }

  test('isSupported returns the native result', () async {
    expect(await EncodedRelay.isSupported(), isTrue);

    supported = false;
    expect(await EncodedRelay.isSupported(), isFalse);
  });

  test('isSupported maps a platform failure to false', () async {
    failSupportCheck = true;
    expect(await EncodedRelay.isSupported(), isFalse);
  });

  test('setPassthroughEnabled passes the enabled flag', () async {
    await EncodedRelay.setPassthroughEnabled(true);
    expect(passthroughArguments, <String, dynamic>{'enabled': true});

    await EncodedRelay.setPassthroughEnabled(false);
    expect(passthroughArguments, <String, dynamic>{'enabled': false});
  });

  test('setPassthroughEnabled throws UnsupportedError when unsupported',
      () async {
    supported = false;

    await expectLater(
      EncodedRelay.setPassthroughEnabled(true),
      throwsA(isA<UnsupportedError>()),
    );
    expect(calls, isNot(contains('encodedRelaySetPassthroughEnabled')));
  });

  test('setPassthroughEnabled reports a platform failure', () async {
    failSetPassthrough = true;

    await expectLater(
      EncodedRelay.setPassthroughEnabled(true),
      throwsA(isA<String>()),
    );
  });

  test('create passes the peer connection and receiver ids', () async {
    final relay = await createRelay();

    expect(relay.id, _relayId);
    expect(relay.displaySourceId, 'whip-relay:$_relayId');
    expect(calls, contains('createEncodedRelay'));
    expect(createArguments, <String, dynamic>{
      'peerConnectionId': _peerConnectionId,
      'receiverId': _receiverId,
      'previewEnabled': false,
    });
    expect(calls, contains('relayEvent:listen'));

    await relay.dispose();
  });

  test('create passes the audio receiver id when one is supplied', () async {
    final relay = await EncodedRelay.create(
      newPeerConnection(),
      newReceiver(),
      audioReceiver: newReceiver(kind: 'audio', id: 'audio-receiver-test'),
    );

    expect(relay.id, _relayId);
    expect(createArguments, <String, dynamic>{
      'peerConnectionId': _peerConnectionId,
      'receiverId': _receiverId,
      'audioReceiverId': 'audio-receiver-test',
      'previewEnabled': false,
    });

    await relay.dispose();
  });

  test('create rejects an audio receiver from another peer connection',
      () async {
    final receiver = RTCRtpReceiverNative(
      'audio-receiver-test',
      MediaStreamTrackNative('track', 'audio', 'audio', true, 'other-pc'),
      RTCRtpParameters.fromMap(<String, dynamic>{
        'transactionId': '',
        'rtcp': <String, dynamic>{'cname': '', 'reducedSize': false},
        'headerExtensions': <dynamic>[],
        'encodings': <dynamic>[],
        'codecs': <dynamic>[],
        'degradationPreference': 'balanced',
      }),
      'other-pc',
    );

    await expectLater(
      EncodedRelay.create(
        newPeerConnection(),
        newReceiver(),
        audioReceiver: receiver,
      ),
      throwsA(isA<ArgumentError>()),
    );
    expect(calls, isNot(contains('createEncodedRelay')));
  });

  test('create throws UnsupportedError when the build has no relay', () async {
    supported = false;

    await expectLater(
      EncodedRelay.create(newPeerConnection(), newReceiver()),
      throwsA(isA<UnsupportedError>()),
    );
    expect(calls, isNot(contains('createEncodedRelay')));
  });

  test('create rejects a receiver from another peer connection', () async {
    final receiver = RTCRtpReceiverNative(
      _receiverId,
      MediaStreamTrackNative('track', 'video', 'video', true, 'other-pc'),
      RTCRtpParameters.fromMap(<String, dynamic>{
        'transactionId': '',
        'rtcp': <String, dynamic>{'cname': '', 'reducedSize': false},
        'headerExtensions': <dynamic>[],
        'encodings': <dynamic>[],
        'codecs': <dynamic>[],
        'degradationPreference': 'balanced',
      }),
      'other-pc',
    );

    await expectLater(
      EncodedRelay.create(newPeerConnection(), receiver),
      throwsA(isA<ArgumentError>()),
    );
    expect(calls, isNot(contains('createEncodedRelay')));
  });

  test('events are parsed into typed relay events', () async {
    final relay = await createRelay();
    final events = <EncodedRelayEvent>[];
    final subscription = relay.events.listen(events.add);

    relay.eventListener(<dynamic, dynamic>{
      'event': 'firstKeyFrame',
      'codec': 'h264',
    });
    relay.eventListener(<dynamic, dynamic>{
      'event': 'resolutionChanged',
      'width': 1280,
      'height': 720,
    });
    relay.eventListener(<dynamic, dynamic>{'event': 'ended'});
    await Future<void>.delayed(Duration.zero);

    expect(events, hasLength(3));
    expect(events[0], isA<EncodedRelayFirstKeyFrame>());
    expect((events[0] as EncodedRelayFirstKeyFrame).codec, 'h264');
    expect(events[1], isA<EncodedRelayResolutionChanged>());
    expect((events[1] as EncodedRelayResolutionChanged).width, 1280);
    expect((events[1] as EncodedRelayResolutionChanged).height, 720);
    expect(events[2], isA<EncodedRelayEnded>());

    await subscription.cancel();
    await relay.dispose();
  });

  test('getStats reads every counter', () async {
    final relay = await createRelay();

    final result = await relay.getStats();

    expect(result.frames, 10);
    expect(result.keyFrames, 1);
    expect(result.dropped, 2);
    expect(result.width, 1920);
    expect(result.height, 1080);
    expect(result.codec, 'h264');
    expect(result.audioPackets, 7);
    expect(result.audioDropped, 3);
    expect(statsArguments, <String, dynamic>{'relayId': _relayId});

    await relay.dispose();
  });

  test('requestKeyFrame passes the relay id', () async {
    final relay = await createRelay();

    await relay.requestKeyFrame();

    expect(keyFrameArguments, <String, dynamic>{'relayId': _relayId});

    await relay.dispose();
  });

  test('create defaults the preview to off', () async {
    final relay = await createRelay();

    expect(relay.previewEnabled, isFalse);

    await relay.dispose();
  });

  test('create passes previewEnabled and reflects it in the getter', () async {
    final relay = await EncodedRelay.create(
      newPeerConnection(),
      newReceiver(),
      previewEnabled: true,
    );
    await Future<void>.delayed(Duration.zero);

    expect(createArguments, <String, dynamic>{
      'peerConnectionId': _peerConnectionId,
      'receiverId': _receiverId,
      'previewEnabled': true,
    });
    expect(relay.previewEnabled, isTrue);

    await relay.dispose();
  });

  test('setPreviewEnabled passes the args and updates the getter', () async {
    final relay = await createRelay();

    await relay.setPreviewEnabled(true);
    expect(previewArguments, <String, dynamic>{
      'relayId': _relayId,
      'enabled': true,
    });
    expect(relay.previewEnabled, isTrue);

    await relay.setPreviewEnabled(false);
    expect(previewArguments, <String, dynamic>{
      'relayId': _relayId,
      'enabled': false,
    });
    expect(relay.previewEnabled, isFalse);

    await relay.dispose();
  });

  test('setPreviewEnabled keeps the last state when the call fails', () async {
    final relay = await createRelay();
    failSetPreview = true;

    await expectLater(relay.setPreviewEnabled(true), throwsA(isA<String>()));
    expect(relay.previewEnabled, isFalse);

    await relay.dispose();
  });

  test('the web stub matches the native api shape', () async {
    await expectLater(
      web.EncodedRelay.create(newPeerConnection(), newReceiver()),
      throwsA(isA<UnsupportedError>()),
    );
    await expectLater(
      web.EncodedRelay.create(
        newPeerConnection(),
        newReceiver(),
        previewEnabled: true,
      ),
      throwsA(isA<UnsupportedError>()),
    );
    await expectLater(
      web.EncodedRelay.setPassthroughEnabled(true),
      throwsA(isA<UnsupportedError>()),
    );
  });

  test('dispose emits ended, cancels the subscription, and is idempotent',
      () async {
    final relay = await createRelay();
    final events = <EncodedRelayEvent>[];
    final subscription = relay.events.listen(events.add);

    await relay.dispose();
    await relay.dispose();
    await Future<void>.delayed(Duration.zero);

    expect(events.whereType<EncodedRelayEnded>(), hasLength(1));
    expect(calls.where((call) => call == 'relayEvent:cancel'), hasLength(1));
    expect(calls.where((call) => call == 'disposeEncodedRelay'), hasLength(1));
    expect(disposeArguments, <String, dynamic>{'relayId': _relayId});
    await subscription.cancel();
  });

  test('dispose does not duplicate an ended event from the native side',
      () async {
    final relay = await createRelay();
    final events = <EncodedRelayEvent>[];
    final subscription = relay.events.listen(events.add);

    relay.eventListener(<dynamic, dynamic>{'event': 'ended'});
    await relay.dispose();
    await Future<void>.delayed(Duration.zero);

    expect(events.whereType<EncodedRelayEnded>(), hasLength(1));
    await subscription.cancel();
  });

  test('dispose after a native ended event still cancels the subscription',
      () async {
    final relay = await createRelay();
    final events = <EncodedRelayEvent>[];
    final subscription = relay.events.listen(events.add);

    relay.eventListener(<dynamic, dynamic>{'event': 'ended'});
    // Once the relay ends natively, its stream handler is removed. Flutter's
    // EventChannel onCancel catches the failed "cancel" call and reports it
    // through FlutterError instead of throwing; dispose still attempts it.
    final reported = <FlutterErrorDetails>[];
    final previousOnError = FlutterError.onError;
    FlutterError.onError = reported.add;
    addTearDown(() => FlutterError.onError = previousOnError);
    relayEventChannel.setMockMethodCallHandler((MethodCall methodCall) async {
      calls.add('relayEvent:${methodCall.method}');
      throw MissingPluginException(
        'No implementation found for method ${methodCall.method}',
      );
    });

    await relay.dispose();
    await Future<void>.delayed(Duration.zero);

    expect(calls.where((call) => call == 'relayEvent:cancel'), hasLength(1));
    expect(disposeArguments, <String, dynamic>{'relayId': _relayId});
    expect(events.whereType<EncodedRelayEnded>(), hasLength(1));
    expect(reported, hasLength(1));
    expect(reported.single.exception, isA<MissingPluginException>());
    await subscription.cancel();
  });

  test(
      'dispose after a native ended event completes when cancel reports an '
      'error', () async {
    final relay = await createRelay();
    relay.eventListener(<dynamic, dynamic>{'event': 'ended'});
    final reported = <FlutterErrorDetails>[];
    final previousOnError = FlutterError.onError;
    FlutterError.onError = reported.add;
    addTearDown(() => FlutterError.onError = previousOnError);
    relayEventChannel.setMockMethodCallHandler((MethodCall methodCall) async {
      calls.add('relayEvent:${methodCall.method}');
      throw PlatformException(code: 'error', message: 'channel closed');
    });

    await relay.dispose();

    expect(calls.where((call) => call == 'relayEvent:cancel'), hasLength(1));
    expect(disposeArguments, <String, dynamic>{'relayId': _relayId});
    expect(reported, hasLength(1));
    expect(reported.single.exception, isA<PlatformException>());
  });
}
