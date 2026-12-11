#ifndef MV_RNNOISE_H_
#define MV_RNNOISE_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MV_RNNOISE_FRAME_SIZE 480
#define MV_RNNOISE_SAMPLE_RATE 48000

typedef struct MvRnnoiseState MvRnnoiseState;

MvRnnoiseState* mv_rnnoise_create(void);
void mv_rnnoise_destroy(MvRnnoiseState* state);

// 48kHz モノラル 480 サンプル（10ms）の int16 PCM を in-place でノイズ除去する。
// 戻り値は RNNoise の VAD 確率（0.0〜1.0）。引数が不正なら -1.0f。
float mv_rnnoise_process_i16(MvRnnoiseState* state, int16_t* pcm, size_t len);

#ifdef __cplusplus
}
#endif

#endif  // MV_RNNOISE_H_
