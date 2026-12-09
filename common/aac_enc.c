#include "aac_enc.h"

/* AAC-LC encoder on faac (LGPL-2.1, https://github.com/FreewareAdvancedAudio/faac).
 * faac takes float input at unity full scale, so the PCM goes in unchanged. */
#include <faac.h>
#include <stdlib.h>
#include <string.h>

struct aac_enc {
  faac_encoder *h;
  faac_encoder_info info;
  float silence[AAC_FRAME_SAMPLES * 2];
  uint8_t *buf; /* faac wants room for its worst case (info.max_output_bytes) */
};

aac_enc_t *aac_enc_open(uint32_t bitrate) {
  aac_enc_t *e = calloc(1, sizeof *e);
  if (!e) return NULL;

  faac_params p;
  if (faac_params_init(&p, sizeof p) != FAAC_OK) goto fail;
  p.sample_rate = 48000;
  p.channels = 2;
  p.object_type = FAAC_OBJ_LC;
  p.bit_rate = bitrate;              /* whole stream, both channels */
  p.rate_control = FAAC_RC_CBR;      /* Twitch asks for constant bitrate */
  p.stream_format = FAAC_STREAM_RAW; /* FLV carries the ASC out of band */
  p.input_format = FAAC_INPUT_FLOAT;
  if (faac_encoder_open(&p, &e->h) != FAAC_OK) goto fail;

  e->info.struct_size = sizeof e->info;
  if (faac_encoder_get_info(e->h, &e->info) != FAAC_OK) goto fail;
  if (e->info.frame_samples != AAC_FRAME_SAMPLES) goto fail;
  if (e->info.asc_size == 0 || e->info.asc_size > sizeof e->info.asc) goto fail;
  e->buf = malloc(e->info.max_output_bytes);
  if (!e->buf) goto fail;
  return e;
fail:
  aac_enc_close(e);
  return NULL;
}

void aac_enc_close(aac_enc_t *e) {
  if (!e) return;
  if (e->h) faac_encoder_close(&e->h);
  free(e->buf);
  free(e);
}

size_t aac_enc_asc(aac_enc_t *e, uint8_t *out, size_t cap) {
  size_t n = e->info.asc_size;
  if (n > cap) return 0;
  memcpy(out, e->info.asc, n);
  return n;
}

/* Priming in samples per channel: access unit j (counting only the ones that
 * come out) decodes to input samples starting at j*1024 - delay. */
uint32_t aac_enc_delay(aac_enc_t *e) { return e->info.encoder_delay; }

/* A stereo AAC-LC frame is at most 1536 bytes (6144 bits per channel), so it
 * always fits the caller's 2048-byte buffer; faac itself asks for more. */
int aac_enc_encode(aac_enc_t *e, const float *pcm, uint8_t *out, size_t cap) {
  uint32_t n = 0;
  faac_status st = faac_encoder_encode(e->h, pcm ? pcm : e->silence, AAC_FRAME_SAMPLES * 2,
                                       e->buf, e->info.max_output_bytes, &n);
  if (st != FAAC_OK || n > cap) return -1;
  memcpy(out, e->buf, n);
  return (int)n;
}
