package org.webrtc.audio;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertSame;

import android.media.AudioDeviceInfo;

import org.junit.Test;

public class WebRtcAudioRecordUtilsTest {

  @Test
  public void nullModuleIsSafe() {
    WebRtcAudioRecordUtils.setPreferredInputDevice(null, null);
    WebRtcAudioRecordUtils.setPreferredInputDevice(null, new TestAudioInputRecorder().createDevice());
  }

  @Test
  public void nullDeviceResetsViaWebRtcAudioRecordWithoutNpe() {
    TestAudioInputRecorder recorder = new TestAudioInputRecorder();
    JavaAudioDeviceModule module = recorder.createModule();

    WebRtcAudioRecordUtils.setPreferredInputDevice(module, null);

    assertEquals(1, recorder.getCallCount());
    assertNull(recorder.getLastDevice());
  }

  @Test
  public void nonNullDeviceIsAppliedViaWebRtcAudioRecord() {
    TestAudioInputRecorder recorder = new TestAudioInputRecorder();
    JavaAudioDeviceModule module = recorder.createModule();
    AudioDeviceInfo device = recorder.createDevice();

    WebRtcAudioRecordUtils.setPreferredInputDevice(module, device);

    assertEquals(1, recorder.getCallCount());
    assertSame(device, recorder.getLastDevice());
  }

  @Test
  public void nullAudioInputIsSafe() {
    TestAudioInputRecorder recorder = new TestAudioInputRecorder();
    JavaAudioDeviceModule module = recorder.createModuleWithoutAudioInput();

    WebRtcAudioRecordUtils.setPreferredInputDevice(module, null);
    WebRtcAudioRecordUtils.setPreferredInputDevice(module, recorder.createDevice());

    assertEquals(0, recorder.getCallCount());
  }

  @Test
  public void runtimeExceptionFromSetPreferredDeviceIsCaught() {
    TestAudioInputRecorder recorder = new TestAudioInputRecorder();
    JavaAudioDeviceModule module = recorder.createModule();
    recorder.failWith(new NullPointerException("recording stopped concurrently"));

    WebRtcAudioRecordUtils.setPreferredInputDevice(module, null);

    assertEquals(1, recorder.getCallCount());
  }

  @Test
  public void illegalStateExceptionFromSetPreferredDeviceIsCaught() {
    TestAudioInputRecorder recorder = new TestAudioInputRecorder();
    JavaAudioDeviceModule module = recorder.createModule();
    AudioDeviceInfo device = recorder.createDevice();
    recorder.failWith(new IllegalStateException("audio record released"));

    WebRtcAudioRecordUtils.setPreferredInputDevice(module, device);

    assertEquals(1, recorder.getCallCount());
    assertSame(device, recorder.getLastDevice());
  }

  @Test
  public void packagePrivateSetPreferredDeviceHandlesNullAudioInput() {
    WebRtcAudioRecordUtils.setPreferredDevice(null, null);
    WebRtcAudioRecordUtils.setPreferredDevice(
        null, new TestAudioInputRecorder().createDevice());
  }
}
