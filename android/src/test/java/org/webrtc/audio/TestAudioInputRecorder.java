package org.webrtc.audio;

import android.content.Context;
import android.media.AudioDeviceInfo;
import android.media.AudioManager;

import java.lang.reflect.Constructor;

/**
 * Test helper that creates a fake {@link JavaAudioDeviceModule} backed by a
 * {@link WebRtcAudioRecord} subclass recording {@code setPreferredDevice} calls.
 */
public final class TestAudioInputRecorder {

  private static final class FakeAudioRecord extends WebRtcAudioRecord {
    int callCount;
    AudioDeviceInfo lastDevice;
    RuntimeException failure;

    FakeAudioRecord() {
      super(null, null, null, 0, 0, null, null, null, null, false, false, 0, 0);
    }

    @Override
    void setPreferredDevice(AudioDeviceInfo device) {
      callCount++;
      lastDevice = device;
      if (failure != null) {
        throw failure;
      }
    }
  }

  private final FakeAudioRecord audioRecord = new FakeAudioRecord();

  public JavaAudioDeviceModule createModule() {
    return allocateModule(audioRecord);
  }

  public JavaAudioDeviceModule createModuleWithoutAudioInput() {
    return allocateModule(null);
  }

  public AudioDeviceInfo createDevice() {
    try {
      Constructor<AudioDeviceInfo> constructor =
          AudioDeviceInfo.class.getDeclaredConstructor();
      constructor.setAccessible(true);
      return constructor.newInstance();
    } catch (Exception e) {
      throw new AssertionError(e);
    }
  }

  public int getCallCount() {
    return audioRecord.callCount;
  }

  public AudioDeviceInfo getLastDevice() {
    return audioRecord.lastDevice;
  }

  public void failWith(RuntimeException failure) {
    audioRecord.failure = failure;
  }

  private static JavaAudioDeviceModule allocateModule(WebRtcAudioRecord audioInput) {
    try {
      Constructor<JavaAudioDeviceModule> constructor =
          JavaAudioDeviceModule.class.getDeclaredConstructor(
              Context.class,
              AudioManager.class,
              WebRtcAudioRecord.class,
              WebRtcAudioTrack.class,
              int.class,
              int.class,
              boolean.class,
              boolean.class);
      constructor.setAccessible(true);
      return constructor.newInstance(
          null, null, audioInput, null, 0, 0, false, false);
    } catch (Exception e) {
      throw new AssertionError(e);
    }
  }
}
