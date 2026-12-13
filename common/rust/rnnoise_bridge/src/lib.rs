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

const LIMITER_KNEE: f32 = 0.95;

#[inline]
fn apply_soft_limiter(v: f32) -> f32 {
    let abs_v = v.abs();
    if abs_v <= LIMITER_KNEE {
        return v;
    }
    let headroom = 1.0 - LIMITER_KNEE;
    let compressed = LIMITER_KNEE + headroom * ((abs_v - LIMITER_KNEE) / headroom).tanh();
    if v >= 0.0 {
        compressed
    } else {
        -compressed
    }
}

/// WebRTC Capture Post-Processing（float32、[-32768.0, 32767.0] スケール）向けの
/// RNNoise + 入力ゲイン状態。48kHz / 32kHz / 16kHz の 10ms フレームに対応する。
pub struct MvCaptureRnnoiseState {
    inner: Box<DenoiseState<'static>>,
    in_buf: [f32; FRAME_SIZE],
    out_buf: [f32; FRAME_SIZE],
    prev_in: f32,
    prev_out: f32,
    last_rate: usize,
}

impl MvCaptureRnnoiseState {
    pub fn new() -> Self {
        Self {
            inner: DenoiseState::new(),
            in_buf: [0.0; FRAME_SIZE],
            out_buf: [0.0; FRAME_SIZE],
            prev_in: 0.0,
            prev_out: 0.0,
            last_rate: 0,
        }
    }

    pub fn reset(&mut self) {
        self.inner = DenoiseState::new();
        self.prev_in = 0.0;
        self.prev_out = 0.0;
        self.last_rate = 0;
    }

    /// 10ms 分の float32 PCM（[-32768.0, 32767.0] スケール）を in-place で処理する。
    ///
    /// DSP 順序はデスクトップ版（MiniaudioRnnoiseCapturer）と同じく
    /// 「RNNoise → 入力ゲイン + ソフトリミッター」。
    pub fn process_f32(
        &mut self,
        samples: &mut [f32],
        sample_rate_hz: usize,
        enable_rnnoise: bool,
        gain_linear: f32,
    ) -> f32 {
        let mut vad = 0.0f32;
        if enable_rnnoise {
            if self.last_rate != 0 && self.last_rate != sample_rate_hz {
                self.reset();
            }
            self.last_rate = sample_rate_hz;

            match (sample_rate_hz, samples.len()) {
                (48000, FRAME_SIZE) => {
                    for (dst, &src) in self.in_buf.iter_mut().zip(samples.iter()) {
                        *dst = if src.is_finite() { src } else { 0.0 };
                    }
                    vad = self.inner.process_frame(&mut self.out_buf, &self.in_buf);
                    samples.copy_from_slice(&self.out_buf);
                }
                (16000, 160) => {
                    // 16kHz (160) -> 48kHz (480): 境界連続の 3x 線形補間
                    let mut prev = self.prev_in;
                    for (i, &raw) in samples.iter().enumerate() {
                        let curr = if raw.is_finite() { raw } else { 0.0 };
                        let diff = curr - prev;
                        let base = i * 3;
                        self.in_buf[base] = prev + diff * (1.0 / 3.0);
                        self.in_buf[base + 1] = prev + diff * (2.0 / 3.0);
                        self.in_buf[base + 2] = curr;
                        prev = curr;
                    }
                    self.prev_in = prev;

                    vad = self.inner.process_frame(&mut self.out_buf, &self.in_buf);

                    // 48kHz (480) -> 16kHz (160): 3 サンプル平均（簡易アンチエイリアス）
                    for (i, dst) in samples.iter_mut().enumerate() {
                        let base = i * 3;
                        *dst = (self.out_buf[base]
                            + self.out_buf[base + 1]
                            + self.out_buf[base + 2])
                            * (1.0 / 3.0);
                    }
                }
                (32000, 320) => {
                    // 32kHz (320) -> 48kHz (480): 2 サンプルを 3 サンプルへ境界連続線形補間
                    let mut prev = self.prev_in;
                    for i in 0..160 {
                        let s0 = if samples[i * 2].is_finite() {
                            samples[i * 2]
                        } else {
                            0.0
                        };
                        let s1 = if samples[i * 2 + 1].is_finite() {
                            samples[i * 2 + 1]
                        } else {
                            0.0
                        };
                        let base = i * 3;
                        self.in_buf[base] = prev * (1.0 / 3.0) + s0 * (2.0 / 3.0);
                        self.in_buf[base + 1] = s0 * (2.0 / 3.0) + s1 * (1.0 / 3.0);
                        self.in_buf[base + 2] = s1;
                        prev = s1;
                    }
                    self.prev_in = prev;

                    vad = self.inner.process_frame(&mut self.out_buf, &self.in_buf);

                    // 48kHz (480) -> 32kHz (320): 対称 3 タップ LPF ([0.25, 0.5, 0.25]) を
                    // 全サンプルに通してから縮小し、偶数/奇数サンプル間の特性差と折り返しを抑える。
                    let mut p = self.prev_out;
                    for j in 0..FRAME_SIZE {
                        let c = self.out_buf[j];
                        let n = if j + 1 < FRAME_SIZE {
                            self.out_buf[j + 1]
                        } else {
                            c
                        };
                        self.in_buf[j] = 0.25 * p + 0.5 * c + 0.25 * n;
                        p = c;
                    }
                    self.prev_out = self.out_buf[FRAME_SIZE - 1];

                    for i in 0..160 {
                        let base = i * 3;
                        samples[i * 2] = (self.in_buf[base] + self.in_buf[base + 1]) * 0.5;
                        samples[i * 2 + 1] = self.in_buf[base + 2];
                    }
                }
                _ => {
                    // 未対応のサンプルレートは安全にパススルーする。
                }
            }
        }

        let gain = if gain_linear.is_finite() && gain_linear > 0.0 {
            gain_linear
        } else {
            1.0
        };
        if (gain - 1.0).abs() > 1e-4 {
            for s in samples.iter_mut() {
                let v = if s.is_finite() { *s } else { 0.0 };
                let norm = (v / 32768.0) * gain;
                let limited = apply_soft_limiter(norm);
                *s = (limited * 32767.0).clamp(-32768.0, 32767.0);
            }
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
    use jni_sys::{jboolean, jclass, jfloat, jint, jlong, jobject, jshortArray, JNIEnv};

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

    #[no_mangle]
    pub unsafe extern "system" fn Java_com_cloudwebrtc_webrtc_audio_CaptureAudioRnnoiseProcessor_nativeCreate(
        _env: *mut JNIEnv,
        _class: jclass,
    ) -> jlong {
        Box::into_raw(Box::new(MvCaptureRnnoiseState::new())) as usize as jlong
    }

    #[no_mangle]
    pub unsafe extern "system" fn Java_com_cloudwebrtc_webrtc_audio_CaptureAudioRnnoiseProcessor_nativeDestroy(
        _env: *mut JNIEnv,
        _class: jclass,
        handle: jlong,
    ) {
        if handle != 0 {
            drop(unsafe { Box::from_raw(handle as usize as *mut MvCaptureRnnoiseState) });
        }
    }

    #[no_mangle]
    pub unsafe extern "system" fn Java_com_cloudwebrtc_webrtc_audio_CaptureAudioRnnoiseProcessor_nativeReset(
        _env: *mut JNIEnv,
        _class: jclass,
        handle: jlong,
    ) {
        if handle != 0 {
            let state = unsafe { &mut *(handle as usize as *mut MvCaptureRnnoiseState) };
            state.reset();
        }
    }

    #[no_mangle]
    pub unsafe extern "system" fn Java_com_cloudwebrtc_webrtc_audio_CaptureAudioRnnoiseProcessor_nativeProcessFloatBuffer(
        env: *mut JNIEnv,
        _class: jclass,
        handle: jlong,
        buffer: jobject,
        num_frames: jint,
        sample_rate_hz: jint,
        enable_rnnoise: jboolean,
        gain_linear: jfloat,
    ) -> jfloat {
        if env.is_null()
            || handle == 0
            || buffer.is_null()
            || num_frames <= 0
            || sample_rate_hz <= 0
        {
            return -1.0;
        }
        let vtable = unsafe { *env };
        if vtable.is_null() {
            return -1.0;
        }
        let Some(get_addr) = (unsafe { (*vtable).GetDirectBufferAddress }) else {
            return -1.0;
        };
        let Some(get_cap) = (unsafe { (*vtable).GetDirectBufferCapacity }) else {
            return -1.0;
        };
        let addr = unsafe { get_addr(env, buffer) };
        let cap = unsafe { get_cap(env, buffer) };
        if addr.is_null() || cap <= 0 {
            return -1.0;
        }
        let count = num_frames as usize;
        let Some(needed_bytes) = count.checked_mul(std::mem::size_of::<f32>()) else {
            return -1.0;
        };
        if needed_bytes > isize::MAX as usize || (cap as u64) < (needed_bytes as u64) {
            return -1.0;
        }
        if (addr as usize) % std::mem::align_of::<f32>() != 0 {
            return -1.0;
        }
        let samples = unsafe { slice::from_raw_parts_mut(addr as *mut f32, count) };
        let state = unsafe { &mut *(handle as usize as *mut MvCaptureRnnoiseState) };
        state.process_f32(
            samples,
            sample_rate_hz as usize,
            enable_rnnoise != 0,
            gain_linear,
        )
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

    fn rms_f32(samples: &[f32]) -> f64 {
        let sum: f64 = samples.iter().map(|&s| (s as f64) * (s as f64)).sum();
        (sum / samples.len() as f64).sqrt()
    }

    #[test]
    fn capture_f32_attenuates_noise_at_48k_32k_16k() {
        for (rate, len) in [(48000usize, 480usize), (32000, 320), (16000, 160)] {
            let mut state = MvCaptureRnnoiseState::new();
            let mut seed: u32 = 0x1234_5678;
            let mut last_in_rms = 0.0;
            let mut last_out_rms = 0.0;
            for _ in 0..100 {
                let mut buf = vec![0.0f32; len];
                for s in &mut buf {
                    seed = seed.wrapping_mul(1664525).wrapping_add(1013904223);
                    *s = (((seed >> 16) as i16) / 16) as f32;
                }
                last_in_rms = rms_f32(&buf);
                let vad = state.process_f32(&mut buf, rate, true, 1.0);
                assert!((0.0..=1.0).contains(&vad), "rate={rate}, vad={vad}");
                assert!(buf.iter().all(|s| s.is_finite()), "rate={rate}");
                last_out_rms = rms_f32(&buf);
            }
            assert!(
                last_out_rms < last_in_rms * 0.8,
                "expected noise attenuation at {rate}Hz: in={last_in_rms}, out={last_out_rms}"
            );
        }
    }

    #[test]
    fn capture_f32_gain_and_soft_limiter() {
        let mut state = MvCaptureRnnoiseState::new();
        // ゲイン +12 dB (約 3.98 倍) で大振幅入力を入れても [-32768, 32767] に収まること。
        let gain_linear = 10.0f32.powf(12.0 / 20.0);
        let mut buf = [20000.0f32; FRAME_SIZE];
        let vad = state.process_f32(&mut buf, 48000, false, gain_linear);
        assert_eq!(vad, 0.0);
        for &s in &buf {
            assert!(s.is_finite());
            assert!((-32768.0..=32767.0).contains(&s), "out of range: {s}");
            // knee (0.95 * 32767 ≈ 31128) より大きく、32767 未満にソフト圧縮される。
            assert!(s > 31128.0 && s <= 32767.0, "unexpected limited value: {s}");
        }
    }

    #[test]
    fn capture_f32_gain_only_scales_linearly_below_knee() {
        let mut state = MvCaptureRnnoiseState::new();
        let mut buf = [1000.0f32; 160];
        state.process_f32(&mut buf, 16000, false, 2.0);
        for &s in &buf {
            assert!((s - 2000.0).abs() < 2.0, "expected ~2000, got {s}");
        }
    }
}
