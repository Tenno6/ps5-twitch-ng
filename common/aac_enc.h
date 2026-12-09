#ifndef AAC_ENC_H
#define AAC_ENC_H

#include <stddef.h>
#include <stdint.h>

/* AAC-LC, 48 kHz stereo, raw access units (no ADTS) for FLV/RTMP.
 * Input is 1024 stereo float32 frames per call. */

#define AAC_FRAME_SAMPLES 1024

typedef struct aac_enc aac_enc_t;

aac_enc_t *aac_enc_open(uint32_t bitrate);
void aac_enc_close(aac_enc_t *e);

/* AudioSpecificConfig (2 bytes for AAC-LC) for the FLV sequence header. */
size_t aac_enc_asc(aac_enc_t *e, uint8_t *out, size_t cap);

/* Encoder delay in samples per channel (priming), for information. */
uint32_t aac_enc_delay(aac_enc_t *e);

/* Encode one 1024-frame chunk. pcm may be NULL for silence. Returns the
 * access unit size in bytes (0 while the encoder is still priming), or <0. */
int aac_enc_encode(aac_enc_t *e, const float *pcm, uint8_t *out, size_t cap);

#endif
