#ifndef STREAM_AVCAP_H
#define STREAM_AVCAP_H

#include <stddef.h>
#include <stdint.h>

typedef struct stream_avcap_cfg {
    uint32_t width;      /* 1280 or 1920 */
    uint32_t height;     /* 720 or 1080 */
    uint32_t fps;        /* 30 or 60 */
    uint32_t bitrate;    /* bps, e.g. 5000000 */
    uint32_t audio_bps;  /* unused here (was the Opus bitrate) */
} stream_avcap_cfg_t;

typedef struct stream_avcap stream_avcap_t;

/* Resolve libSceAvcap2 + libSceResourceArbitrator once per process. */
int stream_avcap_global_init(void);

/* Start HW H.264 video capture + share-ring float32 audio capture. */
stream_avcap_t *stream_avcap_open(const stream_avcap_cfg_t *cfg);

/* Stop and release all handles + ResourceArbitrator(165) display slot. */
void stream_avcap_close(stream_avcap_t *cap);

/* Request an immediate IDR keyframe from the HW encoder. */
void stream_avcap_request_keyframe(stream_avcap_t *cap);

/* Blocking read of one Annex-B H.264 frame (SPS+PPS auto-prepended before IDR).
 * Returns frame length in bytes, 0 on privacy-guard skip, or <0 on fatal error.
 */
int stream_avcap_read_video(stream_avcap_t *cap,
                            uint8_t *out, size_t out_cap,
                            int *is_keyframe, uint64_t *pts_us);

/* Opens audio capture if it is not running yet (it fails while no game is
 * running). Returns 1 when audio is running. Call from the audio pump only. */
int stream_avcap_ensure_audio(stream_avcap_t *cap);

/* twitch: one blocking ReadAudio; returns stereo float32 48 kHz frames copied
 * (up to max_frames), or <0. info16 (optional) receives the raw 16-byte info. */
int stream_avcap_read_audio_pcm(stream_avcap_t *cap, float *out, size_t max_frames,
                                uint8_t *info16);

/* twitch: audio feed for the next open: 5 game audio only (default), 0 the
 * PS5's clip mix (includes the mic when the PS5's clip mic setting is on).
 * stream_avcap_audio_profile() says which feed the open handle uses (-1 none). */
void stream_avcap_set_audio_profile(uint32_t profile);
int stream_avcap_audio_profile(stream_avcap_t *cap);

/* twitch: a second audio handle on another profile (the game feed beside the
 * mic mix, for ducking). Read it from the same thread as the first. */
int stream_avcap_ensure_audio2(stream_avcap_t *cap, uint32_t profile);
int stream_avcap_read_audio2_pcm(stream_avcap_t *cap, float *out, size_t max_frames, uint8_t *info16);
void stream_avcap_reset_audio2(stream_avcap_t *cap);

/* twitch: close audio capture so stream_avcap_ensure_audio() reopens it. */
void stream_avcap_reset_audio(stream_avcap_t *cap);

#endif
