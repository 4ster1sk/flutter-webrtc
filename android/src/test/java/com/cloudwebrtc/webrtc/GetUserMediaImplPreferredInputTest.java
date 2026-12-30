package com.cloudwebrtc.webrtc;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertSame;

import android.media.AudioDeviceInfo;

import java.lang.reflect.Field;

import org.junit.Test;
import org.webrtc.audio.TestAudioInputRecorder;

public class GetUserMediaImplPreferredInputTest {

  private static GetUserMediaImpl newImpl() {
    return new GetUserMediaImpl(null, null);
  }

  private static Field preferredInputField() {
    try {
      Field field = GetUserMediaImpl.class.getDeclaredField("preferredInput");
      field.setAccessible(true);
      return field;
    } catch (Exception e) {
      throw new AssertionError(e);
    }
  }

  private static void setPreferredInput(GetUserMediaImpl impl, AudioDeviceInfo device) {
    try {
      preferredInputField().set(impl, device);
    } catch (Exception e) {
      throw new AssertionError(e);
    }
  }

  private static AudioDeviceInfo getPreferredInput(GetUserMediaImpl impl) {
    try {
      return (AudioDeviceInfo) preferredInputField().get(impl);
    } catch (Exception e) {
      throw new AssertionError(e);
    }
  }

  @Test
  public void removedPreferredInputIsClearedAndResetOnNativeSide() {
    TestAudioInputRecorder recorder = new TestAudioInputRecorder();
    GetUserMediaImpl impl = newImpl();
    impl.audioDeviceModule = recorder.createModule();
    AudioDeviceInfo device = recorder.createDevice();
    setPreferredInput(impl, device);

    impl.handleAudioDevicesRemoved(new AudioDeviceInfo[] {device});

    assertNull(getPreferredInput(impl));
    assertEquals(1, recorder.getCallCount());
    assertNull(recorder.getLastDevice());
  }

  @Test
  public void resetToDefaultClearsPreferredInputAndResetsNativeSide() {
    String[] resetIds = new String[] {"", "   ", "default", "DEFAULT", null};
    for (String resetId : resetIds) {
      TestAudioInputRecorder recorder = new TestAudioInputRecorder();
      GetUserMediaImpl impl = newImpl();
      impl.audioDeviceModule = recorder.createModule();
      setPreferredInput(impl, recorder.createDevice());

      impl.setPreferredInputDevice(resetId);

      assertNull("id=" + resetId, getPreferredInput(impl));
      assertEquals("id=" + resetId, 1, recorder.getCallCount());
      assertNull("id=" + resetId, recorder.getLastDevice());
    }
  }

  @Test
  public void missingInputDeviceFallsBackToDefaultWithoutCrash() {
    TestAudioInputRecorder recorder = new TestAudioInputRecorder();
    GetUserMediaImpl impl = newImpl();
    impl.audioDeviceModule = recorder.createModule();
    setPreferredInput(impl, recorder.createDevice());

    impl.setPreferredInputDevice("does-not-exist");

    assertNull(getPreferredInput(impl));
    assertEquals(1, recorder.getCallCount());
    assertNull(recorder.getLastDevice());
  }

  @Test
  public void applyPreferredInputDeviceAppliesThroughHelper() {
    TestAudioInputRecorder recorder = new TestAudioInputRecorder();
    GetUserMediaImpl impl = newImpl();
    impl.audioDeviceModule = recorder.createModule();
    AudioDeviceInfo device = recorder.createDevice();
    setPreferredInput(impl, device);

    impl.applyPreferredInputDevice();

    assertSame(device, getPreferredInput(impl));
    assertEquals(1, recorder.getCallCount());
    assertSame(device, recorder.getLastDevice());
  }

  @Test
  public void handleAudioDevicesRemovedWithNullArrayPreservesPreferredInput() {
    TestAudioInputRecorder recorder = new TestAudioInputRecorder();
    GetUserMediaImpl impl = newImpl();
    impl.audioDeviceModule = recorder.createModule();
    AudioDeviceInfo device = recorder.createDevice();
    setPreferredInput(impl, device);

    impl.handleAudioDevicesRemoved(null);

    assertSame(device, getPreferredInput(impl));
    assertEquals(0, recorder.getCallCount());
  }

  @Test
  public void handleAudioDevicesRemovedWithOnlyNullEntryPreservesPreferredInput() {
    TestAudioInputRecorder recorder = new TestAudioInputRecorder();
    GetUserMediaImpl impl = newImpl();
    impl.audioDeviceModule = recorder.createModule();
    AudioDeviceInfo device = recorder.createDevice();
    setPreferredInput(impl, device);

    impl.handleAudioDevicesRemoved(new AudioDeviceInfo[] {null});

    assertSame(device, getPreferredInput(impl));
    assertEquals(0, recorder.getCallCount());
  }

  @Test
  public void handleAudioDevicesRemovedWithNullAndMatchingDeviceClearsAndResets() {
    TestAudioInputRecorder recorder = new TestAudioInputRecorder();
    GetUserMediaImpl impl = newImpl();
    impl.audioDeviceModule = recorder.createModule();
    AudioDeviceInfo device = recorder.createDevice();
    setPreferredInput(impl, device);

    impl.handleAudioDevicesRemoved(new AudioDeviceInfo[] {null, device});

    assertNull(getPreferredInput(impl));
    assertEquals(1, recorder.getCallCount());
    assertNull(recorder.getLastDevice());
  }

  @Test
  public void handleAudioDevicesRemovedWithoutPreferredInputDoesNotResetNative() {
    TestAudioInputRecorder recorder = new TestAudioInputRecorder();
    GetUserMediaImpl impl = newImpl();
    impl.audioDeviceModule = recorder.createModule();
    AudioDeviceInfo device = recorder.createDevice();

    impl.handleAudioDevicesRemoved(new AudioDeviceInfo[] {device});

    assertNull(getPreferredInput(impl));
    assertEquals(0, recorder.getCallCount());
  }

  @Test
  public void handleAudioDevicesRemovedClearsPreferredInputWhenNativeResetThrows() {
    TestAudioInputRecorder recorder = new TestAudioInputRecorder();
    GetUserMediaImpl impl = newImpl();
    impl.audioDeviceModule = recorder.createModule();
    AudioDeviceInfo device = recorder.createDevice();
    setPreferredInput(impl, device);
    recorder.failWith(new NullPointerException("recording stopped concurrently"));

    impl.handleAudioDevicesRemoved(new AudioDeviceInfo[] {device});

    assertNull(getPreferredInput(impl));
    assertEquals(1, recorder.getCallCount());
    assertNull(recorder.getLastDevice());
  }

  @Test
  public void applyPreferredInputDeviceWithNullModuleKeepsPreferredInput() {
    GetUserMediaImpl impl = newImpl();
    AudioDeviceInfo device = new TestAudioInputRecorder().createDevice();
    setPreferredInput(impl, device);

    impl.applyPreferredInputDevice();

    assertSame(device, getPreferredInput(impl));
  }

  @Test
  public void nullAudioDeviceModuleIsSafeForRemovalAndReset() {
    GetUserMediaImpl impl = newImpl();
    AudioDeviceInfo device = new TestAudioInputRecorder().createDevice();
    setPreferredInput(impl, device);

    impl.handleAudioDevicesRemoved(new AudioDeviceInfo[] {device});
    assertNull(getPreferredInput(impl));

    setPreferredInput(impl, device);
    impl.setPreferredInputDevice("");
    assertNull(getPreferredInput(impl));
  }
}
