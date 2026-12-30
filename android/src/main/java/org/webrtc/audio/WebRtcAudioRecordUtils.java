package org.webrtc.audio;

import android.media.AudioDeviceInfo;
import android.os.Build;
import android.util.Log;

import androidx.annotation.Nullable;
import androidx.annotation.RequiresApi;

/**
 * It must be in this package, because WebRtcAudioRecord is package-private.
 */
@RequiresApi(api = Build.VERSION_CODES.M)
public final class WebRtcAudioRecordUtils {

    private static final String TAG = "WebRtcAudioRecordUtils";

    private WebRtcAudioRecordUtils() {
    }

    /**
     * Safely applies a preferred input device to the given audio device module.
     *
     * <p>{@link JavaAudioDeviceModule#setPreferredInputDevice(AudioDeviceInfo)} dereferences
     * {@code preferredInputDevice.getId()} without a null check and throws a
     * {@link NullPointerException} when passed {@code null}. Calling
     * {@link WebRtcAudioRecord#setPreferredDevice(AudioDeviceInfo)} directly avoids that bug and
     * supports resetting to the OS default input with {@code null}.
     */
    public static void setPreferredInputDevice(
            @Nullable JavaAudioDeviceModule audioDeviceModule,
            @Nullable AudioDeviceInfo device) {
        if (audioDeviceModule == null) {
            Log.w(TAG, "setPreferredInputDevice: audioDeviceModule is null; ignoring device="
                    + describeDevice(device));
            return;
        }
        WebRtcAudioRecord audioInput = audioDeviceModule.audioInput;
        if (audioInput == null) {
            Log.w(TAG, "setPreferredInputDevice: audioInput is null; ignoring device="
                    + describeDevice(device));
            return;
        }
        setPreferredDevice(audioInput, device);
    }

    static void setPreferredDevice(
            @Nullable WebRtcAudioRecord audioInput,
            @Nullable AudioDeviceInfo device) {
        if (audioInput == null) {
            Log.w(TAG, "setPreferredInputDevice: audioInput is null; ignoring device="
                    + describeDevice(device));
            return;
        }
        try {
            audioInput.setPreferredDevice(device);
            Log.d(TAG, device == null
                    ? "setPreferredInputDevice: reset to OS default input (device=null)"
                    : "setPreferredInputDevice: applied preferred input device ("
                            + describeDevice(device) + ")");
        } catch (RuntimeException e) {
            // WebRtcAudioRecord#setPreferredDevice accesses the volatile audioRecord field
            // without locking, so it can race with recording stop/start and throw NPE or
            // IllegalStateException. Never let that crash the app from a device callback.
            Log.w(TAG, "setPreferredInputDevice: failed to apply preferred input device ("
                    + describeDevice(device) + ")", e);
        }
    }

    private static String describeDevice(@Nullable AudioDeviceInfo device) {
        if (device == null) {
            return "null";
        }
        return "id=" + device.getId() + ", type=" + device.getType();
    }
}
