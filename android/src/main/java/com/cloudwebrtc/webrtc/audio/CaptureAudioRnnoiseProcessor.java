package com.cloudwebrtc.webrtc.audio;

import android.util.Log;

import androidx.annotation.Nullable;

import java.nio.ByteBuffer;

/**
 * WebRTC Capture Post-Processing (ExternalAudioProcessingFactory) processor
 * that applies RNNoise (via libmv_rnnoise.so / nnnoiseless) and real-time
 * microphone input gain with soft limiting on Android.
 *
 * Because this runs inside WebRTC's AudioProcessingModule capture pipeline
 * (after AEC / AGC and before encoding), WebRTC AEC and Android audio routing
 * remain fully functional.
 */
public final class CaptureAudioRnnoiseProcessor
    implements AudioProcessingAdapter.ExternalAudioFrameProcessing {
  private static final String TAG = "CaptureAudioRnnoise";
  private static final double MIN_GAIN_DB = -24.0;
  private static final double MAX_GAIN_DB = 24.0;
  private static final float GAIN_EPSILON = 1e-4f;

  private static final boolean NATIVE_LOADED;

  static {
    boolean loaded = false;
    try {
      System.loadLibrary("mv_rnnoise");
      loaded = true;
    } catch (UnsatisfiedLinkError e) {
      Log.w(TAG, "libmv_rnnoise.so could not be loaded; capture RNNoise disabled", e);
    }
    NATIVE_LOADED = loaded;
  }

  private static native long nativeCreate();
  private static native void nativeDestroy(long handle);
  private static native void nativeReset(long handle);
  private static native float nativeProcessFloatBuffer(
      long handle,
      ByteBuffer buffer,
      int numFrames,
      int sampleRateHz,
      boolean enableRnnoise,
      float gainLinear);

  @Nullable
  private final AudioProcessingController controller;
  private final Object nativeLock = new Object();

  private long nativeHandle = 0L;
  private volatile boolean disposed = false;
  private volatile boolean rnnoiseEnabled = false;
  private volatile float gainLinear = 1.0f;
  private volatile boolean pendingReset = false;
  private volatile int sampleRateHz = 48000;

  public CaptureAudioRnnoiseProcessor(@Nullable AudioProcessingController controller) {
    this.controller = controller;
  }

  public static boolean isNativeAvailable() {
    return NATIVE_LOADED;
  }

  public static float gainDbToLinear(double gainDb) {
    if (Double.isNaN(gainDb) || Double.isInfinite(gainDb)) {
      return 1.0f;
    }
    double clamped = Math.max(MIN_GAIN_DB, Math.min(MAX_GAIN_DB, gainDb));
    return (float) Math.pow(10.0, clamped / 20.0);
  }

  public boolean isActive() {
    if (disposed || !NATIVE_LOADED) {
      return false;
    }
    return rnnoiseEnabled || Math.abs(gainLinear - 1.0f) > GAIN_EPSILON;
  }

  public void configure(boolean enableRnnoise, double gainDb) {
    boolean prevRnnoise = this.rnnoiseEnabled;
    boolean nextRnnoise = NATIVE_LOADED && enableRnnoise;
    float nextGain = gainDbToLinear(gainDb);

    this.rnnoiseEnabled = nextRnnoise;
    this.gainLinear = nextGain;
    if (nextRnnoise && !prevRnnoise) {
      this.pendingReset = true;
    }
    updateBypassFlag();
  }

  public void setInputGainDb(double gainDb) {
    this.gainLinear = gainDbToLinear(gainDb);
    updateBypassFlag();
  }

  public void deactivate() {
    this.rnnoiseEnabled = false;
    this.gainLinear = 1.0f;
    this.pendingReset = true;
    updateBypassFlag();
  }

  public void dispose() {
    disposed = true;
    deactivate();
    synchronized (nativeLock) {
      if (nativeHandle != 0L) {
        nativeDestroy(nativeHandle);
        nativeHandle = 0L;
      }
    }
  }

  private void updateBypassFlag() {
    AudioProcessingController ctrl = this.controller;
    if (ctrl == null || ctrl.externalAudioProcessingFactory == null) {
      return;
    }
    // Only bypass capture post-processing when no other external processor is registered.
    boolean hasOtherProcessors = false;
    synchronized (ctrl.capturePostProcessing.audioProcessors) {
      for (AudioProcessingAdapter.ExternalAudioFrameProcessing p
          : ctrl.capturePostProcessing.audioProcessors) {
        if (p != this) {
          hasOtherProcessors = true;
          break;
        }
      }
    }
    if (hasOtherProcessors) {
      try {
        ctrl.externalAudioProcessingFactory.setBypassFlagForCapturePost(false);
      } catch (IllegalStateException ignored) {
        // Factory already disposed.
      }
      return;
    }
    try {
      ctrl.externalAudioProcessingFactory.setBypassFlagForCapturePost(!isActive());
    } catch (IllegalStateException ignored) {
      // Factory already disposed.
    }
  }

  @Override
  public void initialize(int sampleRateHz, int numChannels) {
    if (sampleRateHz > 0) {
      this.sampleRateHz = sampleRateHz;
    }
    this.pendingReset = true;
  }

  @Override
  public void reset(int newRate) {
    if (newRate > 0) {
      this.sampleRateHz = newRate;
    }
    this.pendingReset = true;
  }

  @Override
  public void process(int numBands, int numFrames, ByteBuffer buffer) {
    if (!isActive() || buffer == null || !buffer.isDirect() || numFrames <= 0) {
      return;
    }
    boolean doRnnoise = this.rnnoiseEnabled;
    float gain = this.gainLinear;
    boolean applyGain = Math.abs(gain - 1.0f) > GAIN_EPSILON;
    if (!doRnnoise && !applyGain) {
      return;
    }

    int rate = numFrames * 100;
    if (rate <= 0) {
      rate = this.sampleRateHz;
    }

    synchronized (nativeLock) {
      if (disposed) {
        return;
      }
      if (nativeHandle == 0L) {
        nativeHandle = nativeCreate();
        if (nativeHandle == 0L) {
          return;
        }
        pendingReset = false;
      } else if (pendingReset) {
        nativeReset(nativeHandle);
        pendingReset = false;
      }
      nativeProcessFloatBuffer(
          nativeHandle, buffer, numFrames, rate, doRnnoise, gain);
    }
  }
}
