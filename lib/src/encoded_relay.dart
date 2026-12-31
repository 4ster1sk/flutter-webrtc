/// Events sent by an encoded relay.
///
/// Kept separate from the platform implementation so the public names are the
/// same on every target.
sealed class EncodedRelayEvent {
  const EncodedRelayEvent();
}

/// The first key frame arrived. The relay starts forwarding from this frame.
class EncodedRelayFirstKeyFrame extends EncodedRelayEvent {
  const EncodedRelayFirstKeyFrame({this.codec = ''});

  /// Relay codec: `h264`.
  final String codec;
}

/// The relayed stream changed resolution.
class EncodedRelayResolutionChanged extends EncodedRelayEvent {
  const EncodedRelayResolutionChanged(this.width, this.height);

  final int width;
  final int height;
}

/// The relay ended, either because it was disposed or because its peer
/// connection closed.
class EncodedRelayEnded extends EncodedRelayEvent {
  const EncodedRelayEnded();
}

/// Counters and the current resolution of an encoded relay.
class EncodedRelayStats {
  const EncodedRelayStats({
    required this.frames,
    required this.keyFrames,
    required this.dropped,
    required this.width,
    required this.height,
    this.codec = '',
    this.audioPackets = 0,
    this.audioDropped = 0,
  });

  /// Frames forwarded to the local source.
  final int frames;

  /// Forwarded frames that were key frames.
  final int keyFrames;

  /// Frames discarded because they were not H.264, arrived before the first
  /// key frame, or could not be converted to an encoded video frame.
  final int dropped;

  /// Width reported by the last forwarded frame, or 0 before the first one.
  final int width;

  /// Height reported by the last forwarded frame, or 0 before the first one.
  final int height;

  /// Codec of the forwarded stream: `h264`, or empty before the first frame.
  final String codec;

  /// Opus packets accepted for the audio relay.
  final int audioPackets;

  /// Audio packets discarded because they were not Opus, did not fit the
  /// carrier, or arrived when the relay was not running.
  final int audioDropped;
}
