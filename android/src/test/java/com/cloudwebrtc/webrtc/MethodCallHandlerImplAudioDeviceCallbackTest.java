package com.cloudwebrtc.webrtc;

import static org.junit.Assert.assertEquals;

import android.media.AudioDeviceInfo;

import androidx.annotation.Nullable;

import java.lang.reflect.Field;

import org.junit.Test;
import org.webrtc.audio.TestAudioInputRecorder;

public class MethodCallHandlerImplAudioDeviceCallbackTest {

  private static final class TestableMethodCallHandlerImpl extends MethodCallHandlerImpl {
    int notifyCallCount;
    RuntimeException notifyFailure;

    TestableMethodCallHandlerImpl() {
      super(null, null, null);
    }

    @Override
    void notifyIfSupportedInputDeviceChanged(@Nullable AudioDeviceInfo[] changedDevices) {
      notifyCallCount++;
      if (notifyFailure != null) {
        throw notifyFailure;
      }
    }
  }

  private static final class FakeGetUserMediaImpl extends GetUserMediaImpl {
    int removedCallCount;
    RuntimeException removedFailure;

    FakeGetUserMediaImpl() {
      super(null, null);
    }

    @Override
    void handleAudioDevicesRemoved(@Nullable AudioDeviceInfo[] removedDevices) {
      removedCallCount++;
      if (removedFailure != null) {
        throw removedFailure;
      }
    }
  }

  private static void setGetUserMediaImpl(
      MethodCallHandlerImpl handler, GetUserMediaImpl getUserMediaImpl) {
    try {
      Field field = MethodCallHandlerImpl.class.getDeclaredField("getUserMediaImpl");
      field.setAccessible(true);
      field.set(handler, getUserMediaImpl);
    } catch (Exception e) {
      throw new AssertionError(e);
    }
  }

  private static AudioDeviceInfo newDevice() {
    return new TestAudioInputRecorder().createDevice();
  }

  @Test
  public void handleAudioDevicesRemovedSwallowsFailureAndStillNotifies() {
    TestableMethodCallHandlerImpl handler = new TestableMethodCallHandlerImpl();
    FakeGetUserMediaImpl getUserMediaImpl = new FakeGetUserMediaImpl();
    getUserMediaImpl.removedFailure = new RuntimeException("removal failed");
    setGetUserMediaImpl(handler, getUserMediaImpl);

    handler.handleAudioDevicesRemoved(new AudioDeviceInfo[] {newDevice()});

    assertEquals(1, getUserMediaImpl.removedCallCount);
    assertEquals(1, handler.notifyCallCount);
  }

  @Test
  public void handleAudioDevicesRemovedSwallowsNotifyFailure() {
    TestableMethodCallHandlerImpl handler = new TestableMethodCallHandlerImpl();
    FakeGetUserMediaImpl getUserMediaImpl = new FakeGetUserMediaImpl();
    setGetUserMediaImpl(handler, getUserMediaImpl);
    handler.notifyFailure = new RuntimeException("notify failed");

    handler.handleAudioDevicesRemoved(new AudioDeviceInfo[] {newDevice()});

    assertEquals(1, getUserMediaImpl.removedCallCount);
    assertEquals(1, handler.notifyCallCount);
  }

  @Test
  public void handleAudioDevicesAddedSwallowsNotifyFailure() {
    TestableMethodCallHandlerImpl handler = new TestableMethodCallHandlerImpl();
    handler.notifyFailure = new RuntimeException("notify failed");

    handler.handleAudioDevicesAdded(new AudioDeviceInfo[] {newDevice()});

    assertEquals(1, handler.notifyCallCount);
  }
}
