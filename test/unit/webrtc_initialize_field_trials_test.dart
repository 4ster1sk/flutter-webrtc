import 'package:flutter/services.dart';

import 'package:flutter_test/flutter_test.dart';

import 'package:flutter_webrtc/src/native/utils.dart';

// Pins the contract of the `fieldTrials` initialize() option: the strings reach
// the native side verbatim, inside the options map, on a single initialize
// call (common/cpp feeds them to InitializeWithFieldTrials()).
void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  final methodChannel = MethodChannel('FlutterWebRTC.Method');

  final calls = <MethodCall>[];

  setUp(() {
    calls.clear();
    WebRTC.initialized = false;
    methodChannel.setMockMethodCallHandler((MethodCall methodCall) async {
      calls.add(methodCall);
      return null;
    });
  });

  tearDown(() {
    methodChannel.setMockMethodCallHandler(null);
    WebRTC.initialized = false;
  });

  test('fieldTrials reach the initialize() call verbatim', () async {
    await WebRTC.initialize(options: <String, dynamic>{
      'logSeverity': 'info',
      'fieldTrials': <String>[
        'WebRTC-CongestionWindow/DropFrame:false/',
      ],
    });

    expect(calls, hasLength(1));
    expect(calls.single.method, 'initialize');
    final options = (calls.single.arguments as Map<dynamic, dynamic>)['options']
        as Map<dynamic, dynamic>;
    expect(options['fieldTrials'],
        <String>['WebRTC-CongestionWindow/DropFrame:false/']);
  });

  test('the first initialize() decides; a second call is a no-op', () async {
    await WebRTC.initialize(options: <String, dynamic>{
      'fieldTrials': <String>['WebRTC-CongestionWindow/DropFrame:false/'],
    });
    await WebRTC.initialize();

    // Field trials are process global, so the plugin must not send a second
    // initialize() that could suggest the trials are re-decidable.
    expect(calls, hasLength(1));
    expect(WebRTC.initialized, isTrue);
  });
}
