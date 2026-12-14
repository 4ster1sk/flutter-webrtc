package com.cloudwebrtc.webrtc.audio;

import android.media.AudioAttributes;
import android.media.AudioFormat;
import android.media.AudioTrack;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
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
import java.util.concurrent.atomic.AtomicLong;

/**
 * Per-remote-audio-track RNNoise denoiser for Android using the shared Rust
 * mv_rnnoise (nnnoiseless) library and a single VOICE_COMMUNICATION AudioTrack.
 */
public final class RemoteAudioRnnoiseEngine {
  private static final String TAG = "RemoteAudioRnnoise";
  private static final int SAMPLE_RATE = 48000;
  private static final int FRAME_SIZE = 480; // 10ms @ 48kHz
  private static final int RING_CAPACITY = 65536; // ~1365ms (power of 2)
  private static final int RING_MASK = RING_CAPACITY - 1;
  private static final int SAMPLES_PER_MS = SAMPLE_RATE / 1000; // 48
  private static final int MIN_JITTER_BUFFER_MS = 20;
  private static final int MAX_JITTER_BUFFER_MS = 200;
  private static final int DEFAULT_JITTER_BUFFER_MS = 40;
  private static final int MAX_OBSERVED_BURST = FRAME_SIZE * 8; // 80ms
  /** producer バースト追従による実効 target の上限（400ms）。 */
  private static final int MAX_ADAPTIVE_TARGET = FRAME_SIZE * 40;
  /** notifyProducerGap 1 回あたりの減衰量（12 samples = 0.25ms）。 */
  private static final int PRODUCER_GAP_DECAY = FRAME_SIZE / 40;
  private static final int DEADBAND_LOW_MARGIN = FRAME_SIZE; // 10ms
  private static final int DEADBAND_HIGH_MARGIN = FRAME_SIZE * 2; // 20ms
  private static final int HARD_DROP_MIN_THRESHOLD = FRAME_SIZE * 12; // 120ms
  private static final int HARD_DROP_EXTRA_MARGIN = FRAME_SIZE * 8; // 80ms
  private static final int FADE_SAMPLES = 120; // 2.5ms
  private static final double MIN_RATE_ADJUST = 0.002; // 0.2%
  private static final double MAX_RATE_ADJUST = 0.015; // 1.5%
  private static final double RATE_SLOPE_PER_SAMPLE = 0.75 / 48000.0;
  private static final float LIMITER_KNEE = 0.95f;
  private static final float MAX_VOLUME = 2.0f;
  /** 診断ログの間隔（5 秒）。 */
  private static final long STATS_LOG_INTERVAL_NS = 5_000_000_000L;

  private static final boolean NATIVE_LOADED;
  private static final RemoteAudioRnnoiseEngine INSTANCE = new RemoteAudioRnnoiseEngine();

  /**
   * Target jitter buffer length in ms (lower bound). Written from the method
   * channel thread and read by the playback thread; volatile is enough because
   * each track re-reads it on every callback.
   */
  private static volatile int jitterBufferMs = DEFAULT_JITTER_BUFFER_MS;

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
  // 統計ログは音声スレッド（URGENT_AUDIO）ではなくメインスレッドで出す。
  private final Handler statsHandler = new Handler(Looper.getMainLooper());

  private RemoteAudioRnnoiseEngine() {}

  public boolean isAvailable() {
    return NATIVE_LOADED;
  }

  /**
   * Sets the remote playback jitter buffer target (ms). The value is a lower
   * bound: the effective target is
   * max(ms, observedCallbackMs + 30, producerBurstMs + 30) and follows the
   * remote sender's burst size up to 400ms. Takes effect for every active
   * track from its next playback callback.
   *
   * @return true if the native engine is loaded (the value is kept regardless).
   */
  public boolean setJitterBufferMs(int ms) {
    int clamped = clampJitterBufferMs(ms);
    int prev = jitterBufferMs;
    jitterBufferMs = clamped;
    if (prev != clamped) {
      Log.d(TAG, "jitter buffer target = " + clamped + "ms");
    }
    return NATIVE_LOADED;
  }

  public static int clampJitterBufferMs(long ms) {
    if (ms < MIN_JITTER_BUFFER_MS) {
      return MIN_JITTER_BUFFER_MS;
    }
    if (ms > MAX_JITTER_BUFFER_MS) {
      return MAX_JITTER_BUFFER_MS;
    }
    return (int) ms;
  }

  public static int clampJitterBufferMs(int ms) {
    return clampJitterBufferMs((long) ms);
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

      created = new TrackProcessor(trackId, track, handle, volume >= 0.0 ? volume : 1.0);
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
    processor.logStatsIfAny();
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
    int burstFrames = Math.max(FRAME_SIZE, Math.min(targetBytes / 2, MAX_OBSERVED_BURST));

    AudioTrack audioTrack = null;
    try {
      AudioTrack.Builder builder = new AudioTrack.Builder()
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
          .setTransferMode(AudioTrack.MODE_STREAM);
      if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
        builder.setPerformanceMode(AudioTrack.PERFORMANCE_MODE_LOW_LATENCY);
      }
      audioTrack = builder.build();

      audioTrack.play();

      float[] mixBuf = new float[FRAME_SIZE];
      short[] outBuf = new short[FRAME_SIZE];
      long nextStatsAt = System.nanoTime() + STATS_LOG_INTERVAL_NS;

      while (playbackRunning.get()) {
        for (int i = 0; i < FRAME_SIZE; i++) {
          mixBuf[i] = 0.0f;
        }
        TrackProcessor[] snapshot = activeSnapshot;
        for (TrackProcessor processor : snapshot) {
          processor.mixInto(mixBuf, FRAME_SIZE, burstFrames);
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

        long now = System.nanoTime();
        if (now >= nextStatsAt) {
          nextStatsAt = now + STATS_LOG_INTERVAL_NS;
          // logd の書き込みで音声スレッドを止めないよう、ログは別スレッドへ委譲する。
          final TrackProcessor[] statsSnapshot = snapshot;
          statsHandler.post(() -> {
            for (TrackProcessor processor : statsSnapshot) {
              processor.logPeriodicStats();
            }
          });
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

  /** 区間統計用の atomic 最小/最大更新（CAS ループ、ロックなし）。 */
  private static void updateMin(AtomicInteger target, int value) {
    int prev = target.get();
    while (value < prev) {
      if (target.compareAndSet(prev, value)) {
        return;
      }
      prev = target.get();
    }
  }

  private static void updateMax(AtomicInteger target, int value) {
    int prev = target.get();
    while (value > prev) {
      if (target.compareAndSet(prev, value)) {
        return;
      }
      prev = target.get();
    }
  }

  private static void updateMax(AtomicLong target, long value) {
    long prev = target.get();
    while (value > prev) {
      if (target.compareAndSet(prev, value)) {
        return;
      }
      prev = target.get();
    }
  }

  /** 区間カウンタを経過秒数で割って毎秒値にする（切り捨て）。 */
  private static long perSecond(long value, double intervalS) {
    return (long) (value / intervalS);
  }

  private static final class TrackProcessor implements AudioTrackSink {
    final String trackId;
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
    private int observedMaxBurst = FRAME_SIZE;
    /**
     * 観測した producer の到着間隔（samples）。producer（WebRTC 音声スレッド）
     * が更新し、consumer（playback スレッド）が読む。即時上昇・緩やか減衰。
     */
    private final AtomicInteger observedProducerGap = new AtomicInteger(0);
    /** 直近の適応分（producer バースト追従のみ）の値（samples）。診断ログ用。 */
    private volatile int lastAdaptiveTarget = 0;
    /** 無音（アンダーラン）区間の継続中フラグ。立ち上がりだけを数える。 */
    private final AtomicBoolean starving = new AtomicBoolean(false);
    /** 直近の mixInto で使った実効 target（samples）。診断ログ用。 */
    private volatile int lastTargetBuffered =
        DEFAULT_JITTER_BUFFER_MS * SAMPLES_PER_MS;
    private double readFrac = 0.0;
    private int fadeInRemaining = 0;
    private final short[] xfadeOld = new short[FADE_SAMPLES];
    private int xfadeRemaining = 0;
    private int xfadeTotal = 0;
    private final AtomicInteger underrunCount = new AtomicInteger(0);
    private final AtomicInteger hardDropCount = new AtomicInteger(0);
    private final AtomicInteger overflowDropCount = new AtomicInteger(0);

    // 区間統計（5 秒ごとの診断ログ用）。producer は WebRTC 音声スレッド、
    // consumer は playback スレッドが更新し、ログ時にメインスレッドが
    // getAndSet(0) で読み取りリセットする（min 系は Integer.MAX_VALUE へ戻す）。
    private final AtomicLong pushedSamples = new AtomicLong(0);
    private final AtomicLong onDataCalls = new AtomicLong(0);
    private final AtomicLong maxGapNs = new AtomicLong(0);
    private final AtomicLong lastOnDataNs = new AtomicLong(0);
    private final AtomicInteger lastInputRate = new AtomicInteger(0);
    private final AtomicLong consumedSamples = new AtomicLong(0);
    private final AtomicInteger cbMin = new AtomicInteger(Integer.MAX_VALUE);
    private final AtomicInteger cbMax = new AtomicInteger(0);
    private final AtomicInteger availMin = new AtomicInteger(Integer.MAX_VALUE);
    private final AtomicInteger availMax = new AtomicInteger(0);
    /** 前回 logPeriodicStats を実行した時刻。ログのメインスレッドのみが更新する。 */
    private final AtomicLong lastStatsNs = new AtomicLong(System.nanoTime());

    TrackProcessor(
        String trackId,
        org.webrtc.AudioTrack track,
        long nativeHandle,
        double initialVolume) {
      this.trackId = trackId;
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
      // ミュート解除直後の巨大な gap で target が跳ねないよう、到着間隔の
      // 観測値をリセットする。
      observedProducerGap.set(0);
      lastOnDataNs.set(0);
      starving.set(false);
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

    /**
     * producer の到着間隔（samples）を通知する。即時に上がり、呼び出し 1 回あたり
     * 1ms ずつ緩やかに減衰する。samples は上限（400ms）に clamp し、0 のときも
     * 減衰だけ進める。producer / consumer どちらから呼んでも安全。
     */
    private void notifyProducerGap(int samples) {
      int clamped = Math.min(Math.max(0, samples), MAX_ADAPTIVE_TARGET);
      int cur = observedProducerGap.get();
      while (true) {
        int decayed = Math.max(0, cur - PRODUCER_GAP_DECAY);
        int next = Math.max(decayed, clamped);
        if (observedProducerGap.compareAndSet(cur, next)) {
          return;
        }
        cur = observedProducerGap.get();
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
        // ミュート期間を maxGap に含めない（解除直後に巨大な gap を出さない）。
        lastOnDataNs.set(System.nanoTime());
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

      // 診断: 有効な onData のみを区間集計する（muted/不正データは上で return）。
      long nowNs = System.nanoTime();
      long prevNs = lastOnDataNs.getAndSet(nowNs);
      if (prevNs > 0L && nowNs > prevNs) {
        updateMax(maxGapNs, nowNs - prevNs);
        // producer の到着間隔（バースト長）を目標バッファ長へ反映する。
        long gapSamples = (nowNs - prevNs) * (long) SAMPLE_RATE / 1_000_000_000L;
        notifyProducerGap((int) Math.min(gapSamples, Integer.MAX_VALUE));
      }
      onDataCalls.incrementAndGet();
      lastInputRate.set(sampleRate);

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
              if (writeToRing(accum, FRAME_SIZE)) {
                pushedSamples.addAndGet(FRAME_SIZE);
              }
            }
          }
          accumLen = 0;
        }
      }
    }

    void logStatsIfAny() {
      int u = underrunCount.get();
      int h = hardDropCount.get();
      int o = overflowDropCount.get();
      if (u > 0 || h > 0 || o > 0) {
        Log.d(TAG, "track stats: underruns=" + u + " hardDrops=" + h + " overflowDrops=" + o);
      }
    }

    /** 5 秒ごとの診断ログ用。メインスレッドからのみ呼ぶ。 */
    void logPeriodicStats() {
      if (!active.get()) {
        return;
      }
      long now = System.nanoTime();
      long prev = lastStatsNs.getAndSet(now);
      double intervalS = (now - prev) / 1_000_000_000.0;
      if (intervalS < 0.05) {
        // メインスレッド詰まりで post が連続実行された場合の過小 interval を防ぐ
        // （初回の 0.1〜0.9 秒窓はそのまま活かす）。
        intervalS = 5.0;
      }
      long pushed = pushedSamples.getAndSet(0);
      long onData = onDataCalls.getAndSet(0);
      long maxGap = maxGapNs.getAndSet(0);
      long consumed = consumedSamples.getAndSet(0);
      int cbLo = cbMin.getAndSet(Integer.MAX_VALUE);
      int cbHi = cbMax.getAndSet(0);
      int availLo = availMin.getAndSet(Integer.MAX_VALUE);
      int availHi = availMax.getAndSet(0);
      int rate = lastInputRate.getAndSet(0);

      String cb = cbLo != Integer.MAX_VALUE ? cbLo + "-" + cbHi : "-";
      String availRange = availLo == Integer.MAX_VALUE
          ? "min=-,max=-"
          : "min=" + (availLo / SAMPLES_PER_MS) + ",max=" + (availHi / SAMPLES_PER_MS);

      Log.d(TAG, "stats track=" + trackId
          + " target=" + (lastTargetBuffered / SAMPLES_PER_MS) + "ms"
          + " adaptive=" + (lastAdaptiveTarget / SAMPLES_PER_MS) + "ms"
          + " avail=" + (availableSamples() / SAMPLES_PER_MS) + "ms(" + availRange + ")"
          + " muted=" + (muted ? "1" : "0")
          + " prod=" + perSecond(pushed, intervalS) + "/s"
          + " cons=" + perSecond(consumed, intervalS) + "/s"
          + " onData=" + perSecond(onData, intervalS) + "/s"
          + " cb=" + cb
          + " maxGap=" + (maxGap / 1_000_000L) + "ms"
          + " rate=" + rate
          + " underruns=" + underrunCount.get()
          + " hardDrops=" + hardDropCount.get()
          + " overflowDrops=" + overflowDropCount.get());
    }

    int availableSamples() {
      return writeIdx.get() - readIdx.get();
    }

    private boolean writeToRing(short[] samples, int count) {
      int w = writeIdx.get();
      int r = readIdx.get();
      int used = w - r;
      int freeSpace = used < RING_CAPACITY ? (RING_CAPACITY - used) : 0;
      if (freeSpace < count) {
        overflowDropCount.incrementAndGet();
        return false;
      }
      for (int i = 0; i < count; i++) {
        ring[(w + i) & RING_MASK] = samples[i];
      }
      writeIdx.lazySet(w + count);
      return true;
    }

    private void resetConsumerStateLocked() {
      readIdx.lazySet(writeIdx.get());
      primed = false;
      readFrac = 0.0;
      fadeInRemaining = 0;
      xfadeRemaining = 0;
      xfadeTotal = 0;
      starving.set(false);
    }

    private float applyTransitions(
        float s, int sampleIdx, boolean underrun, int fadeOutStart, int fadeOutLen) {
      if (xfadeRemaining > 0 && xfadeTotal > 0) {
        int xfadeIdx = xfadeTotal - xfadeRemaining;
        float alpha = (float) (xfadeIdx + 1) / (float) xfadeTotal;
        float oldS = xfadeOld[xfadeIdx];
        s = oldS * (1.0f - alpha) + s * alpha;
        xfadeRemaining--;
      }
      if (fadeInRemaining > 0) {
        int fiIdx = FADE_SAMPLES - fadeInRemaining;
        float gainIn = (float) (fiIdx + 1) / (float) FADE_SAMPLES;
        s *= gainIn;
        fadeInRemaining--;
      }
      if (underrun && fadeOutLen > 0 && sampleIdx >= fadeOutStart) {
        int rem = fadeOutLen - (sampleIdx - fadeOutStart);
        float gainOut = (float) (rem - 1) / (float) fadeOutLen;
        s *= gainOut;
      }
      return s;
    }

    void mixInto(float[] mixBuf, int frameCount, int minBurstFrames) {
      if (!active.get() || frameCount <= 0) {
        return;
      }
      // 診断: デバイスが要求したフレーム数を毎回数える（primed/flush 判定より前）。
      int availAtStart = writeIdx.get() - readIdx.get();
      if (availAtStart < 0) {
        availAtStart = 0;
      }
      consumedSamples.addAndGet(frameCount);
      updateMin(cbMin, frameCount);
      updateMax(cbMax, frameCount);
      updateMin(availMin, availAtStart);
      updateMax(availMax, availAtStart);

      if (flushRequested.getAndSet(false) || muted) {
        resetConsumerStateLocked();
        return;
      }

      int effectiveBurst = Math.max(frameCount, minBurstFrames);
      if (effectiveBurst > observedMaxBurst) {
        observedMaxBurst = Math.min(effectiveBurst, MAX_OBSERVED_BURST);
      }

      int observedGap = observedProducerGap.get();
      int adaptive = Math.min(observedGap + FRAME_SIZE * 3, MAX_ADAPTIVE_TARGET);
      int targetBuffered =
          Math.max(
              Math.max(jitterBufferMs * SAMPLES_PER_MS, observedMaxBurst + FRAME_SIZE * 3),
              adaptive);
      lastTargetBuffered = targetBuffered;
      lastAdaptiveTarget = adaptive;
      // producer のバースト振幅が 80ms を超える場合は、その分だけハードドロップの
      // 余裕を広げる（定常バーストで hard drop が再発しないように）。
      int burstHeadroom = Math.max(HARD_DROP_EXTRA_MARGIN, observedGap);
      int hardDropThreshold =
          Math.max(HARD_DROP_MIN_THRESHOLD, targetBuffered + burstHeadroom);

      int r = readIdx.get();
      int w = writeIdx.get();
      int avail = w - r;

      boolean justPrimed = false;
      if (!primed) {
        if (avail < targetBuffered) {
          return;
        }
        primed = true;
        justPrimed = true;
        readFrac = 0.0;
        fadeInRemaining = FADE_SAMPLES;
        xfadeRemaining = 0;
        xfadeTotal = 0;
        // 初回バーストは gap 未観測（observedGap==0）のまま届くため、
        // 120ms 超の初回バーストを直後に hard drop しないよう初回在庫を反映する。
        if (observedGap == 0 && avail > hardDropThreshold) {
          notifyProducerGap(avail);
        }
      }

      if (!justPrimed && avail > hardDropThreshold) {
        int newR = w - targetBuffered;
        int xfadeLen = Math.min(FADE_SAMPLES, avail);
        for (int i = 0; i < xfadeLen; i++) {
          xfadeOld[i] = ring[(r + i) & RING_MASK];
        }
        xfadeTotal = xfadeLen;
        xfadeRemaining = xfadeLen;
        r = newR;
        avail = w - r;
        readFrac = 0.0;
        hardDropCount.incrementAndGet();
      }

      if (avail <= 0) {
        // 再プリロールはしない。データが戻ったら 2.5ms のフェードインで即復帰する。
        readFrac = 0.0;
        fadeInRemaining = FADE_SAMPLES;
        // 無音区間の立ち上がりだけを 1 回として数える。
        if (starving.compareAndSet(false, true)) {
          underrunCount.incrementAndGet();
        }
        return;
      }

      int lowBand = Math.max(0, targetBuffered - DEADBAND_LOW_MARGIN);
      int highBand = targetBuffered + DEADBAND_HIGH_MARGIN;

      double rate = 1.0;
      if (avail > highBand) {
        double excess = avail - highBand;
        double adj = Math.max(
            MIN_RATE_ADJUST, Math.min(MAX_RATE_ADJUST, excess * RATE_SLOPE_PER_SAMPLE));
        rate = 1.0 + adj;
      } else if (avail < lowBand) {
        double deficit = lowBand - avail;
        double adj = Math.max(
            MIN_RATE_ADJUST, Math.min(MAX_RATE_ADJUST, deficit * RATE_SLOPE_PER_SAMPLE));
        rate = 1.0 - adj;
      }

      float gain = volume;
      boolean applyGain = gain > 0.0001f;
      float scale = gain / 32768.0f;

      if (rate == 1.0 && readFrac < 1e-6) {
        int toRead = Math.min(frameCount, avail);
        boolean underrun = toRead < frameCount;
        int fadeOutLen = underrun ? Math.min(toRead, FADE_SAMPLES) : 0;
        int fadeOutStart = toRead - fadeOutLen;

        for (int i = 0; i < toRead; i++) {
          float s = ring[(r + i) & RING_MASK];
          s = applyTransitions(s, i, underrun, fadeOutStart, fadeOutLen);
          if (applyGain) {
            mixBuf[i] += s * scale;
          }
        }
        readIdx.lazySet(r + toRead);
        readFrac = 0.0;
        if (underrun) {
          // 再プリロールはしない。次のデータでフェードインして即復帰する。
          fadeInRemaining = FADE_SAMPLES;
          if (starving.compareAndSet(false, true)) {
            underrunCount.incrementAndGet();
          }
        } else {
          starving.set(false);
        }
        return;
      }

      double pos = readFrac;
      int maxOut = 0;
      if (pos < (double) avail) {
        double span = (double) avail - 1e-9 - pos;
        if (span >= 0.0) {
          maxOut = (int) Math.floor(span / rate) + 1;
          if (maxOut > frameCount) {
            maxOut = frameCount;
          }
        }
      }

      boolean underrun = maxOut < frameCount;
      int fadeOutLen = underrun ? Math.min(maxOut, FADE_SAMPLES) : 0;
      int fadeOutStart = maxOut - fadeOutLen;

      for (int i = 0; i < maxOut; i++) {
        int idx = (int) pos;
        double frac = pos - idx;
        float s0 = ring[(r + idx) & RING_MASK];
        float s1 = (idx + 1 < avail) ? ring[(r + idx + 1) & RING_MASK] : s0;
        float s = s0 + (float) frac * (s1 - s0);
        s = applyTransitions(s, i, underrun, fadeOutStart, fadeOutLen);
        if (applyGain) {
          mixBuf[i] += s * scale;
        }
        pos += rate;
      }

      int advance = (int) pos;
      if (advance > avail) {
        advance = avail;
        pos = avail;
      }
      readFrac = pos - advance;
      if (rate == 1.0 && readFrac < 1e-4) {
        readFrac = 0.0;
      }
      readIdx.lazySet(r + advance);
      if (underrun) {
        // 再プリロールはしない。次のデータでフェードインして即復帰する。
        readFrac = 0.0;
        fadeInRemaining = FADE_SAMPLES;
        if (starving.compareAndSet(false, true)) {
          underrunCount.incrementAndGet();
        }
      } else {
        starving.set(false);
      }
    }
  }
}
