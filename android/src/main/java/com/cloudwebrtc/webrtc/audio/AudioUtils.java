package com.cloudwebrtc.webrtc.audio;

import android.media.AudioAttributes;
import android.media.AudioDeviceInfo;
import android.media.AudioManager;
import android.os.Build;
import android.util.Log;

import androidx.annotation.Nullable;

import java.util.ArrayList;
import java.util.HashSet;
import java.util.List;
import java.util.Set;

public class AudioUtils {

    private static final String TAG = "AudioUtils";

    @Nullable
    public static Integer getAudioModeForString(@Nullable String audioModeString) {
        if (audioModeString == null) {
            return null;
        }

        Integer audioMode = null;
        switch (audioModeString) {
            case "normal":
                audioMode = AudioManager.MODE_NORMAL;
                break;
            case "callScreening":
                audioMode = AudioManager.MODE_CALL_SCREENING;
                break;
            case "inCall":
                audioMode = AudioManager.MODE_IN_CALL;
                break;
            case "inCommunication":
                audioMode = AudioManager.MODE_IN_COMMUNICATION;
                break;
            case "ringtone":
                audioMode = AudioManager.MODE_RINGTONE;
                break;
            default:
                Log.w(TAG, "Unknown audio mode: " + audioModeString);
                break;
        }

        return audioMode;
    }

    @Nullable
    public static Integer getFocusModeForString(@Nullable String focusModeString) {
        if (focusModeString == null) {
            return null;
        }

        Integer focusMode = null;
        switch (focusModeString) {
            case "gain":
                focusMode = AudioManager.AUDIOFOCUS_GAIN;
                break;
            case "gainTransient":
                focusMode = AudioManager.AUDIOFOCUS_GAIN_TRANSIENT;
                break;
            case "gainTransientExclusive":
                focusMode = AudioManager.AUDIOFOCUS_GAIN_TRANSIENT_EXCLUSIVE;
                break;
            case "gainTransientMayDuck":
                focusMode = AudioManager.AUDIOFOCUS_GAIN_TRANSIENT_MAY_DUCK;
                break;
            case "loss":
                focusMode = AudioManager.AUDIOFOCUS_LOSS;
                break;
            default:
                Log.w(TAG, "Unknown audio focus mode: " + focusModeString);
                break;
        }

        return focusMode;
    }

    @Nullable
    public static Integer getStreamTypeForString(@Nullable String streamTypeString) {
        if (streamTypeString == null) {
            return null;
        }

        Integer streamType = null;
        switch (streamTypeString) {
            case "accessibility":
                streamType = AudioManager.STREAM_ACCESSIBILITY;
                break;
            case "alarm":
                streamType = AudioManager.STREAM_ALARM;
                break;
            case "dtmf":
                streamType = AudioManager.STREAM_DTMF;
                break;
            case "music":
                streamType = AudioManager.STREAM_MUSIC;
                break;
            case "notification":
                streamType = AudioManager.STREAM_NOTIFICATION;
                break;
            case "ring":
                streamType = AudioManager.STREAM_RING;
                break;
            case "system":
                streamType = AudioManager.STREAM_SYSTEM;
                break;
            case "voiceCall":
                streamType = AudioManager.STREAM_VOICE_CALL;
                break;
            default:
                Log.w(TAG, "Unknown audio stream type: " + streamTypeString);
                break;
        }

        return streamType;
    }

    @Nullable
    public static Integer getAudioAttributesUsageTypeForString(@Nullable String usageTypeString) {

        if (usageTypeString == null) {
            return null;
        }

        Integer usageType = null;
        switch (usageTypeString) {
            case "alarm":
                usageType = AudioAttributes.USAGE_ALARM;
                break;
            case "assistanceAccessibility":
                usageType = AudioAttributes.USAGE_ASSISTANCE_ACCESSIBILITY;
                break;
            case "assistanceNavigationGuidance":
                usageType = AudioAttributes.USAGE_ASSISTANCE_NAVIGATION_GUIDANCE;
                break;
            case "assistanceSonification":
                usageType = AudioAttributes.USAGE_ASSISTANCE_SONIFICATION;
                break;
            case "assistant":
                usageType = AudioAttributes.USAGE_ASSISTANT;
                break;
            case "game":
                usageType = AudioAttributes.USAGE_GAME;
                break;
            case "media":
                usageType = AudioAttributes.USAGE_MEDIA;
                break;
            case "notification":
                usageType = AudioAttributes.USAGE_NOTIFICATION;
                break;
            case "notificationEvent":
                usageType = AudioAttributes.USAGE_NOTIFICATION_EVENT;
                break;
            case "notificationRingtone":
                usageType = AudioAttributes.USAGE_NOTIFICATION_RINGTONE;
                break;
            case "unknown":
                usageType = AudioAttributes.USAGE_UNKNOWN;
                break;
            case "voiceCommunication":
                usageType = AudioAttributes.USAGE_VOICE_COMMUNICATION;
                break;
            case "voiceCommunicationSignalling":
                usageType = AudioAttributes.USAGE_VOICE_COMMUNICATION_SIGNALLING;
                break;
            default:
                Log.w(TAG, "Unknown audio attributes usage type: " + usageTypeString);
                break;
        }

        return usageType;
    }

    @Nullable
    public static Integer getAudioAttributesContentTypeFromString(@Nullable String contentTypeString) {

        if (contentTypeString == null) {
            return null;
        }

        Integer contentType = null;
        switch (contentTypeString) {
            case "movie":
                contentType = AudioAttributes.CONTENT_TYPE_MOVIE;
                break;
            case "music":
                contentType = AudioAttributes.CONTENT_TYPE_MUSIC;
                break;
            case "sonification":
                contentType = AudioAttributes.CONTENT_TYPE_SONIFICATION;
                break;
            case "speech":
                contentType = AudioAttributes.CONTENT_TYPE_SPEECH;
                break;
            case "unknown":
                contentType = AudioAttributes.CONTENT_TYPE_UNKNOWN;
                break;
            default:
                Log.w(TAG, "Unknown audio attributes content type:" + contentTypeString);
                break;
        }

        return contentType;

    }

    /**
     * Returns whether the given Android audio device type can be used as an audio input on the
     * current SDK version. Output-only types such as {@link AudioDeviceInfo#TYPE_BUILTIN_SPEAKER}
     * are excluded.
     */
    public static boolean isSupportedAudioInputDeviceType(int type) {
        return isSupportedAudioInputDeviceType(Build.VERSION.SDK_INT, type);
    }

    /**
     * SDK-explicit variant of {@link #isSupportedAudioInputDeviceType(int)} so that JVM tests do
     * not depend on {@code Build.VERSION.SDK_INT}.
     */
    public static boolean isSupportedAudioInputDeviceType(int sdkInt, int type) {
        if (sdkInt < Build.VERSION_CODES.M) {
            return false;
        }
        switch (type) {
            case AudioDeviceInfo.TYPE_BUILTIN_MIC:
            case AudioDeviceInfo.TYPE_WIRED_HEADSET:
            case AudioDeviceInfo.TYPE_BLUETOOTH_SCO:
            case AudioDeviceInfo.TYPE_USB_DEVICE:
            case AudioDeviceInfo.TYPE_USB_ACCESSORY:
                return true;
            case AudioDeviceInfo.TYPE_USB_HEADSET:
                return sdkInt >= Build.VERSION_CODES.O;
            case AudioDeviceInfo.TYPE_BLE_HEADSET:
                return sdkInt >= Build.VERSION_CODES.S;
            default:
                return false;
        }
    }

    /**
     * SDK-explicit variant that also checks whether the device is an input (source). This matters
     * because {@code AudioDeviceCallback} delivers output devices too and USB/BLE types can be
     * output-only.
     */
    public static boolean isSupportedAudioInputDevice(int sdkInt, int type, boolean isSource) {
        return isSource && isSupportedAudioInputDeviceType(sdkInt, type);
    }

    public static boolean isSupportedAudioInputDevice(@Nullable AudioDeviceInfo device) {
        if (device == null || Build.VERSION.SDK_INT < Build.VERSION_CODES.M) {
            return false;
        }
        return isSupportedAudioInputDevice(
                Build.VERSION.SDK_INT, device.getType(), device.isSource());
    }

    public static final class AudioInputDeviceDescriptor {
        public final int type;
        public final int id;
        @Nullable public final String address;
        @Nullable public final String productName;

        public AudioInputDeviceDescriptor(
                int type,
                int id,
                @Nullable String address,
                @Nullable String productName) {
            this.type = type;
            this.id = id;
            this.address = address;
            this.productName = productName;
        }
    }

    public static final class AudioInputDeviceEntry {
        public final AudioInputDeviceDescriptor descriptor;
        public final String deviceId;
        public final String groupId;
        public final String label;

        public AudioInputDeviceEntry(
                AudioInputDeviceDescriptor descriptor,
                String deviceId,
                String groupId,
                String label) {
            this.descriptor = descriptor;
            this.deviceId = deviceId;
            this.groupId = groupId;
            this.label = label;
        }
    }

    @Nullable
    public static AudioInputDeviceDescriptor createAudioInputDeviceDescriptor(
            @Nullable AudioDeviceInfo device) {
        if (device == null || Build.VERSION.SDK_INT < Build.VERSION_CODES.M) {
            return null;
        }
        return new AudioInputDeviceDescriptor(
                device.getType(),
                device.getId(),
                getAudioDeviceAddress(device),
                getAudioProductName(device));
    }

    public static String buildAudioDeviceId(
            int type,
            int id,
            @Nullable String address,
            @Nullable String productName) {
        String trimmedAddress = trimToEmpty(address);
        String trimmedProductName = trimToEmpty(productName);
        switch (type) {
            case AudioDeviceInfo.TYPE_BUILTIN_MIC:
                if (!trimmedAddress.isEmpty()) {
                    return "microphone-" + trimmedAddress;
                }
                return "microphone-" + id;
            case AudioDeviceInfo.TYPE_WIRED_HEADSET:
                return "wired-headset";
            case AudioDeviceInfo.TYPE_BLUETOOTH_SCO:
                return "bluetooth";
            case AudioDeviceInfo.TYPE_USB_HEADSET:
                return "usb-headset-" + buildUsbIdSuffix(id, trimmedAddress, trimmedProductName);
            case AudioDeviceInfo.TYPE_USB_DEVICE:
                return "usb-device-" + buildUsbIdSuffix(id, trimmedAddress, trimmedProductName);
            case AudioDeviceInfo.TYPE_USB_ACCESSORY:
                return "usb-accessory-" + buildUsbIdSuffix(id, trimmedAddress, trimmedProductName);
            case AudioDeviceInfo.TYPE_BLE_HEADSET:
                return "ble-headset-" + buildUsbIdSuffix(id, trimmedAddress, trimmedProductName);
            default:
                return String.valueOf(id);
        }
    }

    public static String buildAudioGroupId(int type) {
        switch (type) {
            case AudioDeviceInfo.TYPE_BUILTIN_MIC:
                return "microphone";
            case AudioDeviceInfo.TYPE_WIRED_HEADSET:
                return "wired-headset";
            case AudioDeviceInfo.TYPE_BLUETOOTH_SCO:
                return "bluetooth";
            case AudioDeviceInfo.TYPE_USB_HEADSET:
                return "usb-headset";
            case AudioDeviceInfo.TYPE_USB_DEVICE:
                return "usb-device";
            case AudioDeviceInfo.TYPE_USB_ACCESSORY:
                return "usb-accessory";
            case AudioDeviceInfo.TYPE_BLE_HEADSET:
                return "ble-headset";
            default:
                return String.valueOf(type);
        }
    }

    public static String buildAudioGroupId(
            int type,
            int id,
            @Nullable String address,
            @Nullable String productName) {
        return buildAudioGroupId(type);
    }

    public static String buildAudioDeviceLabel(
            int type,
            int id,
            @Nullable String address,
            @Nullable String productName) {
        String trimmedAddress = trimToEmpty(address);
        String trimmedProductName = trimToEmpty(productName);
        switch (type) {
            case AudioDeviceInfo.TYPE_BUILTIN_MIC:
                if (!trimmedAddress.isEmpty()) {
                    return "Built-in Microphone (" + trimmedAddress + ")";
                }
                return "Built-in Microphone";
            case AudioDeviceInfo.TYPE_WIRED_HEADSET:
                return "Wired Headset Microphone";
            case AudioDeviceInfo.TYPE_BLUETOOTH_SCO:
                return trimmedProductName.isEmpty() ? "Bluetooth Headset" : trimmedProductName;
            case AudioDeviceInfo.TYPE_USB_HEADSET:
                return trimmedProductName.isEmpty() ? "USB Headset Microphone" : trimmedProductName;
            case AudioDeviceInfo.TYPE_USB_DEVICE:
                return trimmedProductName.isEmpty() ? "USB Audio Device" : trimmedProductName;
            case AudioDeviceInfo.TYPE_USB_ACCESSORY:
                return trimmedProductName.isEmpty() ? "USB Audio Accessory" : trimmedProductName;
            case AudioDeviceInfo.TYPE_BLE_HEADSET:
                return trimmedProductName.isEmpty() ? "Bluetooth LE Headset" : trimmedProductName;
            default:
                return trimmedProductName.isEmpty() ? "Audio" : trimmedProductName;
        }
    }

    /**
     * Resolves deviceId / groupId / label for each descriptor and makes duplicate
     * deviceIds unique by appending "#" + id to the second and later occurrences.
     *
     * <p>Base ids are reserved in a first pass so that a generated duplicate id (for example
     * "usb-headset-same#31") can never steal the legitimate base id of a later device whose
     * computed base id happens to be that string.
     */
    public static List<AudioInputDeviceEntry> resolveAudioInputDeviceEntries(
            @Nullable List<AudioInputDeviceDescriptor> descriptors) {
        List<AudioInputDeviceEntry> entries = new ArrayList<>();
        if (descriptors == null) {
            return entries;
        }
        Set<String> reservedBaseIds = new HashSet<>();
        for (AudioInputDeviceDescriptor descriptor : descriptors) {
            if (descriptor == null) {
                continue;
            }
            reservedBaseIds.add(buildAudioDeviceId(
                    descriptor.type,
                    descriptor.id,
                    descriptor.address,
                    descriptor.productName));
        }
        Set<String> usedDeviceIds = new HashSet<>();
        for (AudioInputDeviceDescriptor descriptor : descriptors) {
            if (descriptor == null) {
                continue;
            }
            String baseId = buildAudioDeviceId(
                    descriptor.type,
                    descriptor.id,
                    descriptor.address,
                    descriptor.productName);
            String uniqueId = baseId;
            if (usedDeviceIds.contains(baseId)) {
                uniqueId = baseId + "#" + descriptor.id;
                int counter = 2;
                while (usedDeviceIds.contains(uniqueId) || reservedBaseIds.contains(uniqueId)) {
                    uniqueId = baseId + "#" + descriptor.id + "-" + counter;
                    counter++;
                }
            }
            usedDeviceIds.add(uniqueId);
            entries.add(new AudioInputDeviceEntry(
                    descriptor,
                    uniqueId,
                    buildAudioGroupId(
                            descriptor.type,
                            descriptor.id,
                            descriptor.address,
                            descriptor.productName),
                    buildAudioDeviceLabel(
                            descriptor.type,
                            descriptor.id,
                            descriptor.address,
                            descriptor.productName)));
        }
        return entries;
    }

    public static List<AudioInputDeviceEntry> resolveAudioInputDeviceEntries(
            @Nullable AudioDeviceInfo[] devices) {
        List<AudioInputDeviceDescriptor> descriptors = new ArrayList<>();
        if (devices != null) {
            for (AudioDeviceInfo device : devices) {
                if (isSupportedAudioInputDevice(device)) {
                    descriptors.add(createAudioInputDeviceDescriptor(device));
                }
            }
        }
        return resolveAudioInputDeviceEntries(descriptors);
    }

    private static String buildUsbIdSuffix(
            int id,
            String trimmedAddress,
            String trimmedProductName) {
        if (!trimmedAddress.isEmpty()) {
            return trimmedAddress;
        }
        String sanitizedProductName = sanitizeProductNameForId(trimmedProductName);
        if (!sanitizedProductName.isEmpty()) {
            return sanitizedProductName;
        }
        return String.valueOf(id);
    }

    /**
     * Normalizes a product name into a lowercase ASCII alphanumeric / hyphen id fragment.
     */
    static String sanitizeProductNameForId(@Nullable String productName) {
        String trimmed = trimToEmpty(productName);
        if (trimmed.isEmpty()) {
            return "";
        }
        StringBuilder builder = new StringBuilder();
        boolean pendingDash = false;
        for (int i = 0; i < trimmed.length(); i++) {
            char c = trimmed.charAt(i);
            boolean asciiAlphanumeric =
                    (c >= 'a' && c <= 'z')
                            || (c >= 'A' && c <= 'Z')
                            || (c >= '0' && c <= '9');
            if (asciiAlphanumeric) {
                if (pendingDash && builder.length() > 0) {
                    builder.append('-');
                }
                pendingDash = false;
                builder.append(Character.toLowerCase(c));
            } else if (builder.length() > 0) {
                pendingDash = true;
            }
        }
        return builder.toString();
    }

    private static String trimToEmpty(@Nullable String value) {
        return value == null ? "" : value.trim();
    }

    @Nullable
    private static String getAudioDeviceAddress(@Nullable AudioDeviceInfo device) {
        if (device == null || Build.VERSION.SDK_INT < Build.VERSION_CODES.P) {
            return "";
        }
        String address = device.getAddress();
        return address == null ? "" : address;
    }

    @Nullable
    private static String getAudioProductName(@Nullable AudioDeviceInfo device) {
        if (device == null || Build.VERSION.SDK_INT < Build.VERSION_CODES.M) {
            return "";
        }
        CharSequence productName = device.getProductName();
        return productName == null ? "" : productName.toString();
    }

    static public String getAudioDeviceId(AudioDeviceInfo device) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.M) {
            return "audio-1";
        }
        return buildAudioDeviceId(
                device.getType(),
                device.getId(),
                getAudioDeviceAddress(device),
                getAudioProductName(device));
    }

    static public String getAudioGroupId(AudioDeviceInfo device) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.M) {
            return "microphone";
        }
        return buildAudioGroupId(
                device.getType(),
                device.getId(),
                getAudioDeviceAddress(device),
                getAudioProductName(device));
    }

    static public String getAudioDeviceLabel(AudioDeviceInfo device) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.M) {
            return "Audio";
        }
        return buildAudioDeviceLabel(
                device.getType(),
                device.getId(),
                getAudioDeviceAddress(device),
                getAudioProductName(device));
    }
}
