package com.cloudwebrtc.webrtc.audio;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import android.media.AudioDeviceInfo;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashSet;
import java.util.List;
import java.util.Set;

import org.junit.Test;

public class AudioUtilsTest {
  private static final int SDK_22 = 22;
  private static final int SDK_23 = 23;
  private static final int SDK_26 = 26;
  private static final int SDK_30 = 30;
  private static final int SDK_31 = 31;
  private static final int SDK_36 = 36;

  @Test
  public void supportedInputTypesIncludeUsbAndBleMicrophonesOnly() {
    assertTrue(AudioUtils.isSupportedAudioInputDeviceType(SDK_36, AudioDeviceInfo.TYPE_BUILTIN_MIC));
    assertTrue(AudioUtils.isSupportedAudioInputDeviceType(SDK_36, AudioDeviceInfo.TYPE_WIRED_HEADSET));
    assertTrue(AudioUtils.isSupportedAudioInputDeviceType(SDK_36, AudioDeviceInfo.TYPE_BLUETOOTH_SCO));
    assertTrue(AudioUtils.isSupportedAudioInputDeviceType(SDK_36, AudioDeviceInfo.TYPE_USB_DEVICE));
    assertTrue(AudioUtils.isSupportedAudioInputDeviceType(SDK_36, AudioDeviceInfo.TYPE_USB_ACCESSORY));
    assertTrue(AudioUtils.isSupportedAudioInputDeviceType(SDK_36, AudioDeviceInfo.TYPE_USB_HEADSET));
    assertTrue(AudioUtils.isSupportedAudioInputDeviceType(SDK_36, AudioDeviceInfo.TYPE_BLE_HEADSET));

    assertFalse(AudioUtils.isSupportedAudioInputDeviceType(SDK_36, AudioDeviceInfo.TYPE_UNKNOWN));
    assertFalse(AudioUtils.isSupportedAudioInputDeviceType(SDK_36, AudioDeviceInfo.TYPE_BUILTIN_EARPIECE));
    assertFalse(AudioUtils.isSupportedAudioInputDeviceType(SDK_36, AudioDeviceInfo.TYPE_BUILTIN_SPEAKER));
    assertFalse(AudioUtils.isSupportedAudioInputDeviceType(SDK_36, AudioDeviceInfo.TYPE_WIRED_HEADPHONES));
    assertFalse(AudioUtils.isSupportedAudioInputDeviceType(SDK_36, AudioDeviceInfo.TYPE_LINE_ANALOG));
    assertFalse(AudioUtils.isSupportedAudioInputDeviceType(SDK_36, AudioDeviceInfo.TYPE_LINE_DIGITAL));
    assertFalse(AudioUtils.isSupportedAudioInputDeviceType(SDK_36, AudioDeviceInfo.TYPE_BLUETOOTH_A2DP));
    assertFalse(AudioUtils.isSupportedAudioInputDeviceType(SDK_36, AudioDeviceInfo.TYPE_HDMI));
    assertFalse(AudioUtils.isSupportedAudioInputDeviceType(SDK_36, AudioDeviceInfo.TYPE_HDMI_ARC));
    assertFalse(AudioUtils.isSupportedAudioInputDeviceType(SDK_36, AudioDeviceInfo.TYPE_DOCK));
    assertFalse(AudioUtils.isSupportedAudioInputDeviceType(SDK_36, AudioDeviceInfo.TYPE_FM));
    assertFalse(AudioUtils.isSupportedAudioInputDeviceType(SDK_36, AudioDeviceInfo.TYPE_FM_TUNER));
    assertFalse(AudioUtils.isSupportedAudioInputDeviceType(SDK_36, AudioDeviceInfo.TYPE_TV_TUNER));
    assertFalse(AudioUtils.isSupportedAudioInputDeviceType(SDK_36, AudioDeviceInfo.TYPE_TELEPHONY));
    assertFalse(AudioUtils.isSupportedAudioInputDeviceType(SDK_36, AudioDeviceInfo.TYPE_AUX_LINE));
    assertFalse(AudioUtils.isSupportedAudioInputDeviceType(SDK_36, AudioDeviceInfo.TYPE_IP));
    assertFalse(AudioUtils.isSupportedAudioInputDeviceType(SDK_36, AudioDeviceInfo.TYPE_BUS));
    assertFalse(AudioUtils.isSupportedAudioInputDeviceType(SDK_36, AudioDeviceInfo.TYPE_HEARING_AID));
    assertFalse(AudioUtils.isSupportedAudioInputDeviceType(SDK_36, AudioDeviceInfo.TYPE_BUILTIN_SPEAKER_SAFE));
    assertFalse(AudioUtils.isSupportedAudioInputDeviceType(SDK_36, AudioDeviceInfo.TYPE_REMOTE_SUBMIX));
    assertFalse(AudioUtils.isSupportedAudioInputDeviceType(SDK_36, AudioDeviceInfo.TYPE_BLE_SPEAKER));
    assertFalse(AudioUtils.isSupportedAudioInputDevice(null));
  }

  @Test
  public void supportedInputTypesAreGatedBySdkVersion() {
    assertFalse(AudioUtils.isSupportedAudioInputDeviceType(SDK_22, AudioDeviceInfo.TYPE_BUILTIN_MIC));
    assertFalse(AudioUtils.isSupportedAudioInputDeviceType(SDK_22, AudioDeviceInfo.TYPE_WIRED_HEADSET));
    assertFalse(AudioUtils.isSupportedAudioInputDeviceType(SDK_22, AudioDeviceInfo.TYPE_BLUETOOTH_SCO));
    assertFalse(AudioUtils.isSupportedAudioInputDeviceType(SDK_22, AudioDeviceInfo.TYPE_USB_DEVICE));
    assertFalse(AudioUtils.isSupportedAudioInputDeviceType(SDK_22, AudioDeviceInfo.TYPE_USB_ACCESSORY));
    assertFalse(AudioUtils.isSupportedAudioInputDeviceType(SDK_22, AudioDeviceInfo.TYPE_USB_HEADSET));
    assertFalse(AudioUtils.isSupportedAudioInputDeviceType(SDK_22, AudioDeviceInfo.TYPE_BLE_HEADSET));

    assertTrue(AudioUtils.isSupportedAudioInputDeviceType(SDK_23, AudioDeviceInfo.TYPE_BUILTIN_MIC));
    assertTrue(AudioUtils.isSupportedAudioInputDeviceType(SDK_23, AudioDeviceInfo.TYPE_WIRED_HEADSET));
    assertTrue(AudioUtils.isSupportedAudioInputDeviceType(SDK_23, AudioDeviceInfo.TYPE_BLUETOOTH_SCO));
    assertTrue(AudioUtils.isSupportedAudioInputDeviceType(SDK_23, AudioDeviceInfo.TYPE_USB_DEVICE));
    assertTrue(AudioUtils.isSupportedAudioInputDeviceType(SDK_23, AudioDeviceInfo.TYPE_USB_ACCESSORY));
    assertFalse(AudioUtils.isSupportedAudioInputDeviceType(SDK_23, AudioDeviceInfo.TYPE_USB_HEADSET));
    assertFalse(AudioUtils.isSupportedAudioInputDeviceType(SDK_23, AudioDeviceInfo.TYPE_BLE_HEADSET));

    assertTrue(AudioUtils.isSupportedAudioInputDeviceType(SDK_26, AudioDeviceInfo.TYPE_USB_HEADSET));
    assertFalse(AudioUtils.isSupportedAudioInputDeviceType(SDK_26, AudioDeviceInfo.TYPE_BLE_HEADSET));

    assertFalse(AudioUtils.isSupportedAudioInputDeviceType(SDK_30, AudioDeviceInfo.TYPE_BLE_HEADSET));

    assertTrue(AudioUtils.isSupportedAudioInputDeviceType(SDK_31, AudioDeviceInfo.TYPE_BLE_HEADSET));
  }

  @Test
  public void supportedInputDeviceRequiresSourceFlag() {
    assertFalse(
        AudioUtils.isSupportedAudioInputDevice(SDK_36, AudioDeviceInfo.TYPE_USB_HEADSET, false));
    assertFalse(
        AudioUtils.isSupportedAudioInputDevice(SDK_36, AudioDeviceInfo.TYPE_BLE_HEADSET, false));
    assertFalse(
        AudioUtils.isSupportedAudioInputDevice(SDK_36, AudioDeviceInfo.TYPE_USB_DEVICE, false));
    assertFalse(
        AudioUtils.isSupportedAudioInputDevice(SDK_36, AudioDeviceInfo.TYPE_BUILTIN_MIC, false));

    assertTrue(
        AudioUtils.isSupportedAudioInputDevice(SDK_36, AudioDeviceInfo.TYPE_USB_HEADSET, true));
    assertTrue(
        AudioUtils.isSupportedAudioInputDevice(SDK_36, AudioDeviceInfo.TYPE_BLE_HEADSET, true));
    assertTrue(
        AudioUtils.isSupportedAudioInputDevice(SDK_36, AudioDeviceInfo.TYPE_USB_DEVICE, true));
    assertTrue(
        AudioUtils.isSupportedAudioInputDevice(SDK_36, AudioDeviceInfo.TYPE_BUILTIN_MIC, true));

    assertFalse(
        AudioUtils.isSupportedAudioInputDevice(SDK_36, AudioDeviceInfo.TYPE_BUILTIN_SPEAKER, true));
    assertFalse(
        AudioUtils.isSupportedAudioInputDevice(SDK_36, AudioDeviceInfo.TYPE_BLUETOOTH_A2DP, true));
    assertFalse(
        AudioUtils.isSupportedAudioInputDevice(SDK_23, AudioDeviceInfo.TYPE_USB_HEADSET, true));
  }

  @Test
  public void builtinMicUsesAddressWhenPresent() {
    assertEquals(
        "microphone-bottom",
        AudioUtils.buildAudioDeviceId(AudioDeviceInfo.TYPE_BUILTIN_MIC, 7, "bottom", "Built-in"));
    assertEquals(
        "microphone",
        AudioUtils.buildAudioGroupId(AudioDeviceInfo.TYPE_BUILTIN_MIC));
    assertEquals(
        "Built-in Microphone (bottom)",
        AudioUtils.buildAudioDeviceLabel(
            AudioDeviceInfo.TYPE_BUILTIN_MIC, 7, "bottom", "Built-in"));
  }

  @Test
  public void builtinMicFallsBackToIdAndOmitsEmptyParentheses() {
    assertEquals(
        "microphone-7",
        AudioUtils.buildAudioDeviceId(AudioDeviceInfo.TYPE_BUILTIN_MIC, 7, "", "Built-in"));
    assertEquals(
        "microphone-8",
        AudioUtils.buildAudioDeviceId(AudioDeviceInfo.TYPE_BUILTIN_MIC, 8, "   ", null));
    assertEquals(
        "microphone-9",
        AudioUtils.buildAudioDeviceId(AudioDeviceInfo.TYPE_BUILTIN_MIC, 9, null, null));
    assertEquals(
        "Built-in Microphone",
        AudioUtils.buildAudioDeviceLabel(
            AudioDeviceInfo.TYPE_BUILTIN_MIC, 7, "   ", "Built-in"));
  }

  @Test
  public void wiredHeadsetKeepsLegacyValues() {
    assertEquals(
        "wired-headset",
        AudioUtils.buildAudioDeviceId(AudioDeviceInfo.TYPE_WIRED_HEADSET, 3, "addr", "Any"));
    assertEquals(
        "wired-headset",
        AudioUtils.buildAudioGroupId(AudioDeviceInfo.TYPE_WIRED_HEADSET));
    assertEquals(
        "Wired Headset Microphone",
        AudioUtils.buildAudioDeviceLabel(
            AudioDeviceInfo.TYPE_WIRED_HEADSET, 3, "addr", "Any"));
  }

  @Test
  public void bluetoothScoKeepsLegacyIdAndUsesProductNameOrFallback() {
    assertEquals(
        "bluetooth",
        AudioUtils.buildAudioDeviceId(
            AudioDeviceInfo.TYPE_BLUETOOTH_SCO, 4, "addr", "Headset"));
    assertEquals(
        "bluetooth",
        AudioUtils.buildAudioGroupId(AudioDeviceInfo.TYPE_BLUETOOTH_SCO));
    assertEquals(
        "My Bluetooth Mic",
        AudioUtils.buildAudioDeviceLabel(
            AudioDeviceInfo.TYPE_BLUETOOTH_SCO, 4, "addr", "  My Bluetooth Mic  "));
    assertEquals(
        "Bluetooth Headset",
        AudioUtils.buildAudioDeviceLabel(
            AudioDeviceInfo.TYPE_BLUETOOTH_SCO, 4, "addr", "   "));
    assertEquals(
        "Bluetooth Headset",
        AudioUtils.buildAudioDeviceLabel(
            AudioDeviceInfo.TYPE_BLUETOOTH_SCO, 4, "addr", null));
  }

  @Test
  public void usbHeadsetUsesAddressThenSanitizedProductNameThenId() {
    assertEquals(
        "usb-headset-1-2",
        AudioUtils.buildAudioDeviceId(
            AudioDeviceInfo.TYPE_USB_HEADSET, 5, "1-2", "USB Mic"));
    assertEquals(
        "usb-headset",
        AudioUtils.buildAudioGroupId(AudioDeviceInfo.TYPE_USB_HEADSET));
    assertEquals(
        "USB Mic",
        AudioUtils.buildAudioDeviceLabel(
            AudioDeviceInfo.TYPE_USB_HEADSET, 5, "1-2", "  USB Mic  "));

    assertEquals(
        "usb-headset-usb-mic-model-2",
        AudioUtils.buildAudioDeviceId(
            AudioDeviceInfo.TYPE_USB_HEADSET, 6, "", " USB Mic (Model 2) "));
    assertEquals(
        "USB Headset Microphone",
        AudioUtils.buildAudioDeviceLabel(
            AudioDeviceInfo.TYPE_USB_HEADSET, 6, "", "   "));
    assertEquals(
        "USB Headset Microphone",
        AudioUtils.buildAudioDeviceLabel(
            AudioDeviceInfo.TYPE_USB_HEADSET, 6, "", null));

    assertEquals(
        "usb-headset-6",
        AudioUtils.buildAudioDeviceId(
            AudioDeviceInfo.TYPE_USB_HEADSET, 6, null, "!!!"));
  }

  @Test
  public void usbDeviceAndAccessoryUseDistinctPrefixesAndLabels() {
    assertEquals(
        "usb-device-usb-mic",
        AudioUtils.buildAudioDeviceId(
            AudioDeviceInfo.TYPE_USB_DEVICE, 10, "", "USB Mic"));
    assertEquals(
        "usb-device",
        AudioUtils.buildAudioGroupId(AudioDeviceInfo.TYPE_USB_DEVICE));
    assertEquals(
        "USB Mic",
        AudioUtils.buildAudioDeviceLabel(
            AudioDeviceInfo.TYPE_USB_DEVICE, 10, "", " USB Mic "));
    assertEquals(
        "USB Audio Device",
        AudioUtils.buildAudioDeviceLabel(
            AudioDeviceInfo.TYPE_USB_DEVICE, 10, "", ""));

    assertEquals(
        "usb-accessory-usb-audio",
        AudioUtils.buildAudioDeviceId(
            AudioDeviceInfo.TYPE_USB_ACCESSORY, 11, "", "USB Audio"));
    assertEquals(
        "usb-accessory",
        AudioUtils.buildAudioGroupId(AudioDeviceInfo.TYPE_USB_ACCESSORY));
    assertEquals(
        "USB Audio Accessory",
        AudioUtils.buildAudioDeviceLabel(
            AudioDeviceInfo.TYPE_USB_ACCESSORY, 11, "", null));
    assertEquals(
        "usb-accessory-11",
        AudioUtils.buildAudioDeviceId(
            AudioDeviceInfo.TYPE_USB_ACCESSORY, 11, "  ", null));
  }

  @Test
  public void bleHeadsetUsesBlePrefixAndFallbackLabel() {
    assertEquals(
        "ble-headset-my-le-mic",
        AudioUtils.buildAudioDeviceId(
            AudioDeviceInfo.TYPE_BLE_HEADSET, 12, "", "My LE Mic"));
    assertEquals(
        "ble-headset",
        AudioUtils.buildAudioGroupId(AudioDeviceInfo.TYPE_BLE_HEADSET));
    assertEquals(
        "My LE Mic",
        AudioUtils.buildAudioDeviceLabel(
            AudioDeviceInfo.TYPE_BLE_HEADSET, 12, "", "My LE Mic"));
    assertEquals(
        "Bluetooth LE Headset",
        AudioUtils.buildAudioDeviceLabel(
            AudioDeviceInfo.TYPE_BLE_HEADSET, 12, "", "   "));
    assertEquals(
        "ble-headset-12",
        AudioUtils.buildAudioDeviceId(
            AudioDeviceInfo.TYPE_BLE_HEADSET, 12, null, "***"));
  }

  @Test
  public void productNameIsSanitizedToAsciiLowercaseAndSingleHyphens() {
    assertEquals(
        "usb-device-my-usb-mic-2",
        AudioUtils.buildAudioDeviceId(
            AudioDeviceInfo.TYPE_USB_DEVICE, 1, "", "  My  USB / Mic!! (2)  "));
    assertEquals(
        "usb-device-mic",
        AudioUtils.buildAudioDeviceId(
            AudioDeviceInfo.TYPE_USB_DEVICE, 1, "", "---Mic---"));
    assertEquals(
        "usb-device-1",
        AudioUtils.buildAudioDeviceId(
            AudioDeviceInfo.TYPE_USB_DEVICE, 1, "", "  @#$%  "));
  }

  @Test
  public void duplicateBaseIdsGetUniqueHashIdSuffix() {
    List<AudioUtils.AudioInputDeviceDescriptor> descriptors = new ArrayList<>(Arrays.asList(
        new AudioUtils.AudioInputDeviceDescriptor(
            AudioDeviceInfo.TYPE_WIRED_HEADSET, 21, "addr1", "Wired"),
        new AudioUtils.AudioInputDeviceDescriptor(
            AudioDeviceInfo.TYPE_WIRED_HEADSET, 22, "addr2", "Wired"),
        new AudioUtils.AudioInputDeviceDescriptor(
            AudioDeviceInfo.TYPE_USB_HEADSET, 30, "same", "USB Headset"),
        new AudioUtils.AudioInputDeviceDescriptor(
            AudioDeviceInfo.TYPE_USB_HEADSET, 31, "same", "USB Headset")));

    List<AudioUtils.AudioInputDeviceEntry> entries =
        AudioUtils.resolveAudioInputDeviceEntries(descriptors);

    assertEquals(4, entries.size());
    assertEquals("wired-headset", entries.get(0).deviceId);
    assertEquals("wired-headset", entries.get(0).groupId);
    assertEquals("Wired Headset Microphone", entries.get(0).label);
    assertEquals("wired-headset#22", entries.get(1).deviceId);
    assertEquals("wired-headset", entries.get(1).groupId);
    assertEquals("usb-headset-same", entries.get(2).deviceId);
    assertEquals("usb-headset", entries.get(2).groupId);
    assertEquals("USB Headset", entries.get(2).label);
    assertEquals("usb-headset-same#31", entries.get(3).deviceId);
    assertEquals("usb-headset", entries.get(3).groupId);
    assertEquals(31, entries.get(3).descriptor.id);
  }

  @Test
  public void duplicateIdCannotStealLaterDevicesBaseId() {
    List<AudioUtils.AudioInputDeviceDescriptor> descriptors = new ArrayList<>(Arrays.asList(
        new AudioUtils.AudioInputDeviceDescriptor(
            AudioDeviceInfo.TYPE_USB_HEADSET, 30, "same", "USB Headset"),
        new AudioUtils.AudioInputDeviceDescriptor(
            AudioDeviceInfo.TYPE_USB_HEADSET, 31, "same", "USB Headset"),
        new AudioUtils.AudioInputDeviceDescriptor(
            AudioDeviceInfo.TYPE_USB_HEADSET, 32, "same#31", "USB Headset")));

    List<AudioUtils.AudioInputDeviceEntry> entries =
        AudioUtils.resolveAudioInputDeviceEntries(descriptors);

    assertEquals(3, entries.size());
    assertEquals("usb-headset-same", entries.get(0).deviceId);
    assertEquals("usb-headset-same#31-2", entries.get(1).deviceId);
    assertEquals("usb-headset-same#31", entries.get(2).deviceId);
    assertEquals(32, entries.get(2).descriptor.id);

    Set<String> ids = new HashSet<>();
    for (AudioUtils.AudioInputDeviceEntry entry : entries) {
      ids.add(entry.deviceId);
    }
    assertEquals(3, ids.size());
  }

  @Test
  public void duplicateIdCannotStealEarlierDevicesBaseIdRegardlessOfOrder() {
    List<AudioUtils.AudioInputDeviceDescriptor> descriptors = new ArrayList<>(Arrays.asList(
        new AudioUtils.AudioInputDeviceDescriptor(
            AudioDeviceInfo.TYPE_USB_HEADSET, 32, "same#31", "USB Headset"),
        new AudioUtils.AudioInputDeviceDescriptor(
            AudioDeviceInfo.TYPE_USB_HEADSET, 30, "same", "USB Headset"),
        new AudioUtils.AudioInputDeviceDescriptor(
            AudioDeviceInfo.TYPE_USB_HEADSET, 31, "same", "USB Headset")));

    List<AudioUtils.AudioInputDeviceEntry> entries =
        AudioUtils.resolveAudioInputDeviceEntries(descriptors);

    assertEquals(3, entries.size());
    assertEquals("usb-headset-same#31", entries.get(0).deviceId);
    assertEquals("usb-headset-same", entries.get(1).deviceId);
    assertEquals("usb-headset-same#31-2", entries.get(2).deviceId);

    Set<String> ids = new HashSet<>();
    for (AudioUtils.AudioInputDeviceEntry entry : entries) {
      ids.add(entry.deviceId);
    }
    assertEquals(3, ids.size());
  }

  @Test
  public void resolveEntriesHandlesNullListAndNullDescriptors() {
    assertTrue(AudioUtils.resolveAudioInputDeviceEntries(
        (List<AudioUtils.AudioInputDeviceDescriptor>) null).isEmpty());

    AudioUtils.AudioInputDeviceDescriptor valid =
        new AudioUtils.AudioInputDeviceDescriptor(
            AudioDeviceInfo.TYPE_BUILTIN_MIC, 3, "bottom", "Built-in");
    List<AudioUtils.AudioInputDeviceEntry> entries =
        AudioUtils.resolveAudioInputDeviceEntries(
            Arrays.<AudioUtils.AudioInputDeviceDescriptor>asList(null, valid, null));

    assertEquals(1, entries.size());
    assertEquals("microphone-bottom", entries.get(0).deviceId);
    assertEquals(3, entries.get(0).descriptor.id);
  }

  @Test
  public void unknownTypeKeepsFallbackIdGroupAndLabel() {
    assertEquals(
        "5",
        AudioUtils.buildAudioDeviceId(AudioDeviceInfo.TYPE_BUILTIN_SPEAKER, 5, "a", "Speaker"));
    assertEquals(
        String.valueOf(AudioDeviceInfo.TYPE_BUILTIN_SPEAKER),
        AudioUtils.buildAudioGroupId(AudioDeviceInfo.TYPE_BUILTIN_SPEAKER));
    assertEquals(
        "Speaker",
        AudioUtils.buildAudioDeviceLabel(
            AudioDeviceInfo.TYPE_BUILTIN_SPEAKER, 5, "a", "Speaker"));
    assertEquals(
        "Audio",
        AudioUtils.buildAudioDeviceLabel(
            AudioDeviceInfo.TYPE_BUILTIN_SPEAKER, 5, "a", ""));
  }
}
