package com.cloudwebrtc.webrtc.audio;

import android.media.AudioAttributes;
import android.media.AudioFormat;
import android.media.AudioTrack;
import android.os.Process;
import android.util.Log;

import androidx.annotation.Nullable;

import org.webrtc.AudioTrackSink;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * Per-remote-audio-track RNNoise denoiser for Android using the shared Rust
 * mv_rnnoise (nnnoiseless) library and a single VOICE_COMMUNICATION AudioTrack.
 */
public final class RemoteAudioRnnoiseEngine {
  private static final String TAG = "RemoteAudioRnnoise";
  private static final int SAMPLE_RATE = 48000;
  private static final int FRAME_SIZE = 480; // 10ms @ 48kHz
  private static final int RING_CAPACITY = 4096; // ~85ms (power of 2)
  private static final int RING_MASK = RING_CAPACITY - 1;
  private static final int PREROLL_SAMPLES = FRAME_SIZE * 2; // 20ms
  private static final int MAX_BUFFERED_SAMPLES = FRAME_SIZE * 6; // 60ms
  private static final float LIMITER_KNEE = 0.95f;
  private static final float MAX_VOLUME = 2.0f;

  private static final boolean NATIVE_LOADED;
  private static final RemoteAudioRnnoiseEngine INSTANCE = new RemoteAudioRnnoiseEngine();

  static {
    boolean loaded = false;
    try {
      System.loadLibrary("mv_rnnoise");
      loaded = true;
    } catch (UnsatisfiedLinkError e) {
      Log.w(TAG, "libmv_rnnoise.so could not be loaded; remote RNNoise disabled", e);
    }
    NATIVE_LOADED = loaded;
  }

  private static native long nativeCreate();
  private static native void nativeDestroy(long handle);
  private static native float nativeProcessI16(long handle, short[] pcm, int offset, int len);

  public static RemoteAudioRnnoiseEngine getInstance() {
    return INSTANCE;
  }

  private final Object lock = new Object();
  private final Map<String, TrackProcessor> tracks = new HashMap<>();
  private volatile TrackProcessor[] activeSnapshot = new TrackProcessor[0];

  @Nullable
  private Thread playbackThread;
  private final AtomicBoolean playbackRunning = new AtomicBoolean(false);

  private RemoteAudioRnnoiseEngine() {}

  public boolean isAvailable() {
    return NATIVE_LOADED;
  }

  public boolean setTrackNoiseSuppression(
      String trackId,
      @Nullable org.webrtc.AudioTrack track,
      boolean enabled,
      double volume) {
    if (!enabled) {
      TrackProcessor removed = null;
      synchronized (lock) {
        removed = tracks.remove(trackId);
        if (removed != null) {
          removed.deactivate();
          rebuildSnapshotLocked();
          if (tracks.isEmpty()) {
            stopPlaybackLocked();
          }
        }
      }
      if (removed != null) {
        detachAndRelease(removed, true, volume);
      } else if (track != null && volume >= 0.0) {
        safeSetVolume(track, volume);
      }
      return true;
    }

    if (!NATIVE_LOADED || track == null) {
      return false;
    }

    TrackProcessor replaced = null;
    TrackProcessor created = null;
    synchronized (lock) {
      TrackProcessor existing = tracks.get(trackId);
      if (existing != null) {
        if (existing.track == track) {
          if (volume >= 0.0) {
            existing.setVolume(volume);
          }
          safeSetVolume(track, 0.0);
          return true;
        }
        replaced = tracks.remove(trackId);
        replaced.deactivate();
      }

      long handle = nativeCreate();
      if (handle == 0L) {
        Log.e(TAG, "nativeCreate() returned 0");
        rebuildSnapshotLocked();
        return false;
      }

      created = new TrackProcessor(track, handle, volume >= 0.0 ? volume : 1.0);
      tracks.put(trackId, created);
      rebuildSnapshotLocked();
      startPlaybackIfNeededLocked();
    }

    if (replaced != null) {
      detachAndRelease(replaced, false, -1.0);
    }

    safeSetVolume(track, 0.0);
    try {
      track.addSink(created);
    } catch (Exception e) {
      Log.e(TAG, "Failed to add AudioTrackSink for " + trackId, e);
      removeTrack(trackId);
      return false;
    }
    return true;
  }

  public boolean updateTrackVolume(String trackId, double volume) {
    TrackProcessor processor;
    synchronized (lock) {
      processor = tracks.get(trackId);
      if (processor == null) {
        return false;
      }
      processor.setVolume(volume);
    }
    safeSetVolume(processor.track, 0.0);
    return true;
  }

  public void setTrackMuted(String trackId, boolean muted) {
    synchronized (lock) {
      TrackProcessor processor = tracks.get(trackId);
      if (processor != null) {
        processor.setMuted(muted);
      }
    }
  }

  public void removeTrack(String trackId) {
    TrackProcessor removed;
    synchronized (lock) {
      removed = tracks.remove(trackId);
      if (removed == null) {
        return;
      }
      removed.deactivate();
      rebuildSnapshotLocked();
      if (tracks.isEmpty()) {
        stopPlaybackLocked();
      }
    }
    detachAndRelease(removed, false, -1.0);
  }

  public void shutdown() {
    List<TrackProcessor> removed;
    synchronized (lock) {
      removed = new ArrayList<>(tracks.values());
      tracks.clear();
      for (TrackProcessor p : removed) {
        p.deactivate();
      }
      rebuildSnapshotLocked();
      stopPlaybackLocked();
    }
    for (TrackProcessor p : removed) {
      detachAndRelease(p, false, -1.0);
    }
  }

  private void rebuildSnapshotLocked() {
    activeSnapshot = tracks.values().toArray(new TrackProcessor[0]);
  }

  private void detachAndRelease(
      TrackProcessor processor, boolean restoreVolume, double explicitVolume) {
    try {
      processor.track.removeSink(processor);
    } catch (Exception e) {
      Log.w(TAG, "removeSink failed", e);
    }
    if (restoreVolume) {
      double vol = explicitVolume >= 0.0 ? explicitVolume : processor.getVolume();
      safeSetVolume(processor.track, vol);
    }
    processor.releaseNative();
  }

  private static void safeSetVolume(org.webrtc.AudioTrack track, double volume) {
    try {
      track.setVolume(volume);
    } catch (Exception e) {
      Log.w(TAG, "setVolume failed", e);
    }
  }

  private void startPlaybackIfNeededLocked() {
    if (playbackRunning.get()) {
      return;
    }
    playbackRunning.set(true);
    playbackThread = new Thread(this::playbackLoop, "mv-remote-rnnoise-playback");
    playbackThread.start();
  }

  private void stopPlaybackLocked() {
    playbackRunning.set(false);
    Thread t = playbackThread;
    playbackThread = null;
    if (t != null && t != Thread.currentThread()) {
      t.interrupt();
    }
  }

  private void playbackLoop() {
    Process.setThreadPriority(Process.THREAD_PRIORITY_URGENT_AUDIO);
    int minBufBytes = AudioTrack.getMinBufferSize(
        SAMPLE_RATE, AudioFormat.CHANNEL_OUT_MONO, AudioFormat.ENCODING_PCM_16BIT);
    int targetBytes = Math.max(minBufBytes, FRAME_SIZE * 2 * 4); // >= 40ms

    AudioTrack audioTrack = null;
    try {
      audioTrack = new AudioTrack.Builder()
          .setAudioAttributes(
              new AudioAttributes.Builder()
                  .setUsage(AudioAttributes.USAGE_VOICE_COMMUNICATION)
                  .setContentType(AudioAttributes.CONTENT_TYPE_SPEECH)
                  .build())
          .setAudioFormat(
              new AudioFormat.Builder()
                  .setSampleRate(SAMPLE_RATE)
                  .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                  .setChannelMask(AudioFormat.CHANNEL_OUT_MONO)
                  .build())
          .setBufferSizeInBytes(targetBytes)
          .setTransferMode(AudioTrack.MODE_STREAM)
          .build();

      audioTrack.play();

      float[] mixBuf = new float[FRAME_SIZE];
      short[] outBuf = new short[FRAME_SIZE];

      while (playbackRunning.get()) {
        for (int i = 0; i < FRAME_SIZE; i++) {
          mixBuf[i] = 0.0f;
        }
        TrackProcessor[] snapshot = activeSnapshot;
        for (TrackProcessor processor : snapshot) {
          processor.mixInto(mixBuf, FRAME_SIZE);
        }
        for (int i = 0; i < FRAME_SIZE; i++) {
          float limited = applySoftLimiter(mixBuf[i]);
          float scaled = limited * 32767.0f;
          if (scaled > 32767.0f) {
            scaled = 32767.0f;
          } else if (scaled < -32768.0f) {
            scaled = -32768.0f;
          }
          outBuf[i] = (short) Math.round(scaled);
        }
        int written = audioTrack.write(outBuf, 0, FRAME_SIZE);
        if (written < 0) {
          Log.w(TAG, "AudioTrack.write returned " + written);
          break;
        }
      }
    } catch (Exception e) {
      if (playbackRunning.get()) {
        Log.e(TAG, "Playback loop error", e);
      }
    } finally {
      if (audioTrack != null) {
        try {
          audioTrack.stop();
        } catch (Exception ignored) {
        }
        try {
          audioTrack.release();
        } catch (Exception ignored) {
        }
      }
    }
  }

  private static float applySoftLimiter(float v) {
    float absV = Math.abs(v);
    if (absV <= LIMITER_KNEE) {
      return v;
    }
    float headroom = 1.0f - LIMITER_KNEE;
    float compressed =
        LIMITER_KNEE + headroom * (float) Math.tanh((absV - LIMITER_KNEE) / headroom);
    return v >= 0.0f ? compressed : -compressed;
  }

  private static float clampVolume(double v) {
    if (Double.isNaN(v) || v < 0.0) {
      return 0.0f;
    }
    if (v > MAX_VOLUME) {
      return MAX_VOLUME;
    }
    return (float) v;
  }

  private static final class TrackProcessor implements AudioTrackSink {
    final org.webrtc.AudioTrack track;
    private final Object nativeLock = new Object();
    private long nativeHandle;

    private volatile float volume;
    private volatile boolean muted;
    private final AtomicBoolean active = new AtomicBoolean(true);
    private final AtomicBoolean flushRequested = new AtomicBoolean(false);

    // Producer-side scratch buffers (WebRTC audio thread).
    private short[] monoScratch = new short[FRAME_SIZE];
    private short[] resampleScratch = new short[FRAME_SIZE * 2];
    private final short[] accum = new short[FRAME_SIZE];
    private int accumLen = 0;
    private int lastSampleRate = 0;
    private double resamplePos = 0.0;
    private short prevSample = 0;

    // Lock-free SPSC ring buffer.
    private final short[] ring = new short[RING_CAPACITY];
    private final AtomicInteger readIdx = new AtomicInteger(0);
    private final AtomicInteger writeIdx = new AtomicInteger(0);
    private boolean primed = false;

    TrackProcessor(org.webrtc.AudioTrack track, long nativeHandle, double initialVolume) {
      this.track = track;
      this.nativeHandle = nativeHandle;
      this.volume = clampVolume(initialVolume);
      boolean enabled = true;
      try {
        enabled = track.enabled();
      } catch (Exception ignored) {
      }
      this.muted = !enabled;
    }

    void setVolume(double v) {
      this.volume = clampVolume(v);
    }

    float getVolume() {
      return this.volume;
    }

    void setMuted(boolean m) {
      this.muted = m;
      if (m) {
        flushRequested.set(true);
      }
    }

    void deactivate() {
      active.set(false);
    }

    void releaseNative() {
      synchronized (nativeLock) {
        if (nativeHandle != 0L) {
          nativeDestroy(nativeHandle);
          nativeHandle = 0L;
        }
      }
    }

    @Override
    public void onData(
        ByteBuffer audioData,
        int bitsPerSample,
        int sampleRate,
        int numberOfChannels,
        int numberOfFrames,
        long absoluteCaptureTimestampMs) {
      if (!active.get()) {
        return;
      }
      if (audioData == null
          || bitsPerSample != 16
          || sampleRate <= 0
          || numberOfChannels <= 0
          || numberOfFrames <= 0) {
        return;
      }
      if (muted) {
        accumLen = 0;
        return;
      }

      if (monoScratch.length < numberOfFrames) {
        monoScratch = new short[numberOfFrames];
      }

      ByteBuffer dup = audioData.duplicate().order(ByteOrder.LITTLE_ENDIAN);
      int bytesNeeded = numberOfFrames * numberOfChannels * 2;
      if (dup.remaining() < bytesNeeded) {
        return;
      }
      int basePos = dup.position();
      if (numberOfChannels == 1) {
        for (int i = 0; i < numberOfFrames; i++) {
          monoScratch[i] = dup.getShort(basePos + i * 2);
        }
      } else {
        for (int i = 0; i < numberOfFrames; i++) {
          int sum = 0;
          int frameBase = basePos + i * numberOfChannels * 2;
          for (int ch = 0; ch < numberOfChannels; ch++) {
            sum += dup.getShort(frameBase + ch * 2);
          }
          monoScratch[i] = (short) (sum / numberOfChannels);
        }
      }

      if (sampleRate == SAMPLE_RATE) {
        lastSampleRate = SAMPLE_RATE;
        pushMono48k(monoScratch, numberOfFrames);
        return;
      }

      if (lastSampleRate != sampleRate) {
        lastSampleRate = sampleRate;
        resamplePos = 0.0;
        prevSample = monoScratch[0];
      }

      double step = (double) sampleRate / (double) SAMPLE_RATE;
      int outCount = 0;
      double inLen = (double) numberOfFrames;
      while (resamplePos < inLen) {
        int idx = (int) Math.floor(resamplePos);
        double frac = resamplePos - idx;
        float s0 = (idx <= 0) ? prevSample : monoScratch[idx - 1];
        float s1 = monoScratch[idx];
        float interp = s0 + (float) frac * (s1 - s0);
        if (interp > 32767.0f) {
          interp = 32767.0f;
        } else if (interp < -32768.0f) {
          interp = -32768.0f;
        }
        if (outCount >= resampleScratch.length) {
          short[] grown = new short[resampleScratch.length * 2];
          System.arraycopy(resampleScratch, 0, grown, 0, outCount);
          resampleScratch = grown;
        }
        resampleScratch[outCount++] = (short) Math.round(interp);
        resamplePos += step;
      }
      resamplePos -= inLen;
      prevSample = monoScratch[numberOfFrames - 1];

      if (outCount > 0) {
        pushMono48k(resampleScratch, outCount);
      }
    }

    private void pushMono48k(short[] samples, int count) {
      int offset = 0;
      while (offset < count) {
        int need = FRAME_SIZE - accumLen;
        int take = Math.min(need, count - offset);
        System.arraycopy(samples, offset, accum, accumLen, take);
        accumLen += take;
        offset += take;

        if (accumLen == FRAME_SIZE) {
          synchronized (nativeLock) {
            if (nativeHandle != 0L && active.get()) {
              nativeProcessI16(nativeHandle, accum, 0, FRAME_SIZE);
              writeToRing(accum, FRAME_SIZE);
            }
          }
          accumLen = 0;
        }
      }
    }

    private void writeToRing(short[] samples, int count) {
      int w = writeIdx.get();
      int r = readIdx.get();
      int used = w - r;
      int freeSpace = used < RING_CAPACITY ? (RING_CAPACITY - used) : 0;
      if (freeSpace < count) {
        return;
      }
      for (int i = 0; i < count; i++) {
        ring[(w + i) & RING_MASK] = samples[i];
      }
      writeIdx.lazySet(w + count);
    }

    void mixInto(float[] mixBuf, int frameCount) {
      if (!active.get()) {
        return;
      }
      if (flushRequested.getAndSet(false) || muted) {
        readIdx.lazySet(writeIdx.get());
        primed = false;
        return;
      }

      int r = readIdx.get();
      int w = writeIdx.get();
      int avail = w - r;

      if (!primed) {
        if (avail < PREROLL_SAMPLES) {
          return;
        }
        primed = true;
      }

      if (avail > MAX_BUFFERED_SAMPLES) {
        int drop = avail - PREROLL_SAMPLES;
        r += drop;
        avail -= drop;
      }

      int toRead = Math.min(frameCount, avail);
      if (toRead == 0) {
        primed = false;
        return;
      }

      float gain = volume;
      if (gain > 0.0001f) {
        float scale = gain / 32768.0f;
        for (int i = 0; i < toRead; i++) {
          mixBuf[i] += ring[(r + i) & RING_MASK] * scale;
        }
      }
      readIdx.lazySet(r + toRead);
      if (toRead < frameCount) {
        primed = false;
      }
    }
  }
}
