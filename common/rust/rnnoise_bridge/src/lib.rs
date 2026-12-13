use std::slice;

use nnnoiseless::{DenoiseState, FRAME_SIZE};

/// C 側から不透明ポインタとして扱う RNNoise 状態。
pub struct MvRnnoiseState {
    inner: Box<DenoiseState<'static>>,
    in_buf: [f32; FRAME_SIZE],
    out_buf: [f32; FRAME_SIZE],
}

impl MvRnnoiseState {
    fn new() -> Self {
        Self {
            inner: DenoiseState::new(),
            in_buf: [0.0; FRAME_SIZE],
            out_buf: [0.0; FRAME_SIZE],
        }
    }

    /// 48kHz / 480 サンプル（10ms）の int16 PCM を in-place でノイズ除去する。
    fn process_i16(&mut self, pcm: &mut [i16]) -> f32 {
        debug_assert_eq!(pcm.len(), FRAME_SIZE);
        for (dst, &src) in self.in_buf.iter_mut().zip(pcm.iter()) {
            // nnnoiseless は C 版 RNNoise と同じく [-32768.0, 32767.0] スケールを期待する。
            *dst = src as f32;
        }
        let vad = self.inner.process_frame(&mut self.out_buf, &self.in_buf);
        for (dst, &src) in pcm.iter_mut().zip(self.out_buf.iter()) {
            *dst = src.round().clamp(i16::MIN as f32, i16::MAX as f32) as i16;
        }
        vad
    }
}

#[no_mangle]
pub extern "C" fn mv_rnnoise_create() -> *mut MvRnnoiseState {
    Box::into_raw(Box::new(MvRnnoiseState::new()))
}

#[no_mangle]
pub unsafe extern "C" fn mv_rnnoise_destroy(state: *mut MvRnnoiseState) {
    if !state.is_null() {
        drop(unsafe { Box::from_raw(state) });
    }
}

#[no_mangle]
pub unsafe extern "C" fn mv_rnnoise_process_i16(
    state: *mut MvRnnoiseState,
    pcm: *mut i16,
    len: usize,
) -> f32 {
    if state.is_null()
        || pcm.is_null()
        || len != FRAME_SIZE
        || (pcm as usize) % std::mem::align_of::<i16>() != 0
    {
        return -1.0;
    }
    let state = unsafe { &mut *state };
    let buf = unsafe { slice::from_raw_parts_mut(pcm, len) };
    state.process_i16(buf)
}

#[cfg(target_os = "android")]
mod android_jni {
    use super::*;
    use jni_sys::{jclass, jfloat, jint, jlong, jshortArray, JNIEnv};

    #[no_mangle]
    pub unsafe extern "system" fn Java_com_cloudwebrtc_webrtc_audio_RemoteAudioRnnoiseEngine_nativeCreate(
        _env: *mut JNIEnv,
        _class: jclass,
    ) -> jlong {
        mv_rnnoise_create() as jlong
    }

    #[no_mangle]
    pub unsafe extern "system" fn Java_com_cloudwebrtc_webrtc_audio_RemoteAudioRnnoiseEngine_nativeDestroy(
        _env: *mut JNIEnv,
        _class: jclass,
        handle: jlong,
    ) {
        if handle != 0 {
            unsafe { mv_rnnoise_destroy(handle as *mut MvRnnoiseState) };
        }
    }

    #[no_mangle]
    pub unsafe extern "system" fn Java_com_cloudwebrtc_webrtc_audio_RemoteAudioRnnoiseEngine_nativeProcessI16(
        env: *mut JNIEnv,
        _class: jclass,
        handle: jlong,
        pcm: jshortArray,
        offset: jint,
        len: jint,
    ) -> jfloat {
        if env.is_null()
            || handle == 0
            || pcm.is_null()
            || offset < 0
            || len as usize != FRAME_SIZE
        {
            return -1.0;
        }
        let vtable = unsafe { *env };
        if vtable.is_null() {
            return -1.0;
        }
        let Some(get_len) = (unsafe { (*vtable).GetArrayLength }) else {
            return -1.0;
        };
        let Some(get_region) = (unsafe { (*vtable).GetShortArrayRegion }) else {
            return -1.0;
        };
        let Some(set_region) = (unsafe { (*vtable).SetShortArrayRegion }) else {
            return -1.0;
        };
        let array_len = unsafe { get_len(env, pcm) };
        if offset.checked_add(len).map_or(true, |end| end > array_len) {
            return -1.0;
        }
        let mut frame = [0i16; FRAME_SIZE];
        unsafe { get_region(env, pcm, offset, len, frame.as_mut_ptr()) };
        let state = unsafe { &mut *(handle as *mut MvRnnoiseState) };
        let vad = state.process_i16(&mut frame);
        unsafe { set_region(env, pcm, offset, len, frame.as_ptr()) };
        vad
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn rms(samples: &[i16]) -> f64 {
        let sum: f64 = samples.iter().map(|&s| (s as f64) * (s as f64)).sum();
        (sum / samples.len() as f64).sqrt()
    }

    #[test]
    fn frame_size_is_480() {
        assert_eq!(FRAME_SIZE, 480);
    }

    #[test]
    fn invalid_args_return_negative_one() {
        let state = mv_rnnoise_create();
        let mut buf = [0i16; 100];
        unsafe {
            assert_eq!(mv_rnnoise_process_i16(std::ptr::null_mut(), buf.as_mut_ptr(), 480), -1.0);
            assert_eq!(mv_rnnoise_process_i16(state, std::ptr::null_mut(), 480), -1.0);
            assert_eq!(mv_rnnoise_process_i16(state, buf.as_mut_ptr(), 100), -1.0);
            mv_rnnoise_destroy(state);
            mv_rnnoise_destroy(std::ptr::null_mut());
        }
    }

    #[test]
    fn silence_stays_silent() {
        let state = mv_rnnoise_create();
        let mut buf = [0i16; FRAME_SIZE];
        let vad = unsafe { mv_rnnoise_process_i16(state, buf.as_mut_ptr(), FRAME_SIZE) };
        unsafe { mv_rnnoise_destroy(state) };
        assert!((0.0..=1.0).contains(&vad));
        assert!(rms(&buf) < 1.0);
    }

    #[test]
    fn stationary_noise_is_attenuated() {
        let state = mv_rnnoise_create();
        // 決定的な疑似乱数ノイズ（LCG）を 100 フレーム（1 秒）通して減衰を確認する。
        let mut seed: u32 = 0x1234_5678;
        let mut last_in_rms = 0.0;
        let mut last_out_rms = 0.0;
        for _ in 0..100 {
            let mut buf = [0i16; FRAME_SIZE];
            for s in &mut buf {
                seed = seed.wrapping_mul(1664525).wrapping_add(1013904223);
                // 振幅 約 ±2000 の定常ノイズ
                *s = (((seed >> 16) as i16) / 16) as i16;
            }
            last_in_rms = rms(&buf);
            let vad = unsafe { mv_rnnoise_process_i16(state, buf.as_mut_ptr(), FRAME_SIZE) };
            assert!((0.0..=1.0).contains(&vad));
            last_out_rms = rms(&buf);
        }
        unsafe { mv_rnnoise_destroy(state) };
        assert!(
            last_out_rms < last_in_rms * 0.8,
            "expected noise attenuation: in={last_in_rms}, out={last_out_rms}"
        );
    }
}
