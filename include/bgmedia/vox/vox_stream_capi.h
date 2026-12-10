#ifndef BGMEDIA_VOX_STREAM_CAPI_H
#define BGMEDIA_VOX_STREAM_CAPI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct bgm_vox_stream bgm_vox_stream;

typedef enum bgm_vox_stream_mode {
    BGM_VOX_STREAM_BYPASS = 0,
    BGM_VOX_STREAM_VOICE_ACTIVITY = 1,
    /* Optional narrowband filtering of known mains hum, not general denoise. */
    BGM_VOX_STREAM_HUM_FILTER_50_HZ = 2,
    BGM_VOX_STREAM_HUM_FILTER_60_HZ = 3,
    /* Optional profile-based broadband suppression with a 10 ms output delay. */
    BGM_VOX_STREAM_DENOISE = 4
} bgm_vox_stream_mode;

typedef enum bgm_vox_stream_status {
    BGM_VOX_STREAM_OK = 0,
    BGM_VOX_STREAM_INVALID_ARGUMENT = 1,
    BGM_VOX_STREAM_UNSUPPORTED_FORMAT = 2,
    BGM_VOX_STREAM_OUT_OF_MEMORY = 3
} bgm_vox_stream_status;

typedef enum bgm_vox_stream_activity {
    BGM_VOX_STREAM_ACTIVITY_DISABLED = 0,
    BGM_VOX_STREAM_ACTIVITY_INACTIVE = 1,
    BGM_VOX_STREAM_ACTIVITY_CANDIDATE = 2
} bgm_vox_stream_activity;

/* Creates a fixed 10 ms mono PCM16 session at 16000 or 48000 Hz.
 * On failure, *out_stream is NULL if out_stream was provided.
 * A session belongs to one worker; serialize all calls. */
int bgm_vox_stream_create(uint32_t sample_rate, int mode, bgm_vox_stream** out_stream);
void bgm_vox_stream_destroy(bgm_vox_stream* stream);

/* Clear all history and the learned noise profile after a route change, gap or new capture.
 * NULL is a no-op. */
void bgm_vox_stream_reset(bgm_vox_stream* stream);

/* Denoise mode only: supply one 10 ms frame of known background without speech.
 * Pass at least 10 consecutive frames from the current route (100 ms). Leading
 * frames of unknown content must not be used. This trains the power spectrum
 * without advancing playback/capture timing; it has no output. An invalid
 * request leaves the session unchanged. No allocation or locks. */
int bgm_vox_stream_learn_noise_s16(bgm_vox_stream* stream, const int16_t* noise, size_t frames);

/* Exactly one frame per call: 160 or 480 input samples according to the
 * configured rate; out_capacity counts samples, not bytes. Bypass and voice
 * activity modes preserve PCM bit-for-bit. The optional hum modes modify
 * PCM without adding frame buffering. Denoise always returns one frame with
 * 10 ms algorithmic delay; first output after create/reset is zero padding.
 * Discard that padding and feed one zero frame at end-of-stream to recover
 * the delayed tail. Without a trained profile the signal is not attenuated
 * but still delayed. No mode changes sample count.
 * Input and output may overlap. If activity is non-NULL it points to a separate
 * int and receives a relative energy hint (not speech probability) in the voice
 * activity mode; otherwise it receives DISABLED. No allocation or locks after
 * creation.
 * On invalid arguments, output, optional activity and session state are unchanged. */
int bgm_vox_stream_process_s16(bgm_vox_stream* stream, const int16_t* in,
                               size_t frames, int16_t* out, size_t out_capacity,
                               int* activity);

#ifdef __cplusplus
}
#endif

#endif /* BGMEDIA_VOX_STREAM_CAPI_H */
