#ifndef FLUTTER_ENCODED_RELAY_POLICY_HXX
#define FLUTTER_ENCODED_RELAY_POLICY_HXX

// Frame-forwarding decisions of the encoded relay that are worth keeping free
// of libwebrtc and Flutter types so they can be unit tested on their own.

#include <cstddef>
#include <cstdint>

namespace flutter_webrtc_plugin {
namespace relay_policy {

// Decides whether an incoming encoded video frame has to wait for a key frame
// before it can be relayed.
//
// The relay rewrites only the frame metadata, so the bitstream it forwards has
// to stay consistent with the resolution recorded on the frame: an H.264 delta
// frame is decoded against the parameter sets of the key frame it belongs to.
// Once the sender switches its stream parameters (OBS changing its output
// resolution), frames from the new stream can only be forwarded together with
// the parameter sets that describe them, which arrive with the next key frame.
//
// `width`/`height` are what the frame itself reports; only frames carrying
// their own parameter set report one, so most delta frames arrive as 0x0.
// `known_width`/`known_height` are the values of the last frame that was
// relayed. `dropping` is the state left by the previous frame.
//
// Key frames always end the wait: they carry (or define the start of) the new
// parameter set, even when their own size cannot be read back out of the
// bitstream.
inline bool ShouldWaitForKeyFrame(bool dropping,
                                  bool is_key_frame,
                                  int width,
                                  int height,
                                  int known_width,
                                  int known_height) {
  if (is_key_frame) return false;
  if (dropping) return true;
  const bool known = known_width > 0 && known_height > 0;
  if (width > 0 && height > 0 && known &&
      (width != known_width || height != known_height)) {
    return true;
  }
  return false;
}

// Returns the 90 kHz ticks to advance the video pacer between two RTP
// timestamps. The subtraction is wrap-safe. Same or very small forward deltas
// map to 1 ms so repeated frames do not burst; a backward/out-of-order
// timestamp maps to 0 so the caller can rebase the timeline; very large
// forward jumps are clamped to 1 s.
inline uint32_t FrameIntervalTicks(uint32_t previous_rtp_timestamp,
                                   uint32_t next_rtp_timestamp) {
  const uint32_t delta = next_rtp_timestamp - previous_rtp_timestamp;
  if (delta > 0x80000000u) {
    return 0;
  }
  if (delta < 90u) {
    return 90u;
  }
  if (delta > 90000u) {
    return 90000u;
  }
  return delta;
}

// Scales a frame interval down smoothly when frames have queued up behind
// the video pacer so temporary bursts drain without jumping straight to
// back-to-back delivery. The result is clamped to at least 90 ticks (1 ms
// in 90 kHz units) so frames never collapse into the same millisecond.
inline uint32_t PacedFrameIntervalTicks(uint32_t interval_ticks,
                                        size_t queued_frames) {
  if (interval_ticks == 0) {
    return 0;
  }
  if (queued_frames <= 2) {
    return interval_ticks;
  }
  uint32_t scaled = interval_ticks;
  if (queued_frames <= 6) {
    scaled = static_cast<uint32_t>(
        (static_cast<uint64_t>(interval_ticks) * 85u) / 100u);
  } else if (queued_frames <= 15) {
    scaled = static_cast<uint32_t>(
        (static_cast<uint64_t>(interval_ticks) * 70u) / 100u);
  } else {
    scaled = static_cast<uint32_t>(
        (static_cast<uint64_t>(interval_ticks) * 50u) / 100u);
  }
  return scaled < 90u ? 90u : scaled;
}

// Returns true when queueing another encoded video frame of `incoming_bytes`
// would exceed either the frame-count or byte-size limit of the relay's video
// queue. An empty queue never overflows so a single frame larger than the byte
// cap can still be forwarded; the next frame then triggers the overflow.
inline bool ShouldOverflowVideoQueue(size_t queued_frames,
                                     size_t queued_bytes,
                                     size_t incoming_bytes,
                                     size_t max_frames,
                                     size_t max_bytes) {
  if (queued_frames == 0) return false;
  if (queued_frames >= max_frames) return true;
  if (incoming_bytes > max_bytes) return true;
  return queued_bytes > max_bytes - incoming_bytes;
}

// Converts a cumulative number of 90 kHz RTP ticks to microseconds, rounded to
// the nearest microsecond. Pacing from a cumulative tick total avoids the drift
// of rounding every frame interval separately.
inline int64_t RtpTicksToMicros(uint64_t ticks) {
  return static_cast<int64_t>((ticks * 1000u + 45u) / 90u);
}

}  // namespace relay_policy
}  // namespace flutter_webrtc_plugin

#endif  // FLUTTER_ENCODED_RELAY_POLICY_HXX
