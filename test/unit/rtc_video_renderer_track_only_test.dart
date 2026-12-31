import 'package:flutter/services.dart';

import 'package:flutter_test/flutter_test.dart';

import 'package:flutter_webrtc/src/native/rtc_video_renderer_impl.dart';

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  final methodChannel = MethodChannel('FlutterWebRTC.Method');
  final textureChannel = MethodChannel('FlutterWebRTC/Texture7');
  Map<dynamic, dynamic>? setSrcObjectArguments;

  setUp(() {
    setSrcObjectArguments = null;
    methodChannel.setMockMethodCallHandler((MethodCall methodCall) async {
      switch (methodCall.method) {
        case 'createVideoRenderer':
          return <String, dynamic>{'textureId': 7};
        case 'videoRendererSetSrcObject':
          setSrcObjectArguments = methodCall.arguments as Map<dynamic, dynamic>;
          return null;
        case 'videoRendererDispose':
          return null;
        default:
          return null;
      }
    });
    textureChannel.setMockMethodCallHandler((MethodCall methodCall) async {
      return null;
    });
  });

  tearDown(() {
    methodChannel.setMockMethodCallHandler(null);
    textureChannel.setMockMethodCallHandler(null);
  });

  test('a track-only source enables rendering without a stream', () async {
    final renderer = RTCVideoRenderer();
    await renderer.initialize();

    await renderer.setSrcObject(stream: null, trackId: 'remote-video-track');

    expect(setSrcObjectArguments?['streamId'], '');
    expect(setSrcObjectArguments?['trackId'], 'remote-video-track');
    expect(renderer.renderVideo, isTrue);

    renderer.eventListener(<dynamic, dynamic>{
      'event': 'didTextureChangeVideoSize',
      'width': 1280,
      'height': 720,
    });
    renderer
        .eventListener(<dynamic, dynamic>{'event': 'didFirstFrameRendered'});
    expect(renderer.value.renderVideo, isTrue);
    expect(renderer.value.width, 1280);

    await renderer.setSrcObject(stream: null, trackId: 'other-video-track');
    expect(renderer.renderVideo, isTrue);
    expect(renderer.value.renderVideo, isTrue);
    expect(renderer.value.width, 1280);

    await renderer.setSrcObject(stream: null);
    expect(renderer.renderVideo, isFalse);
    expect(renderer.value.renderVideo, isFalse);

    await renderer.dispose();
  });
}
