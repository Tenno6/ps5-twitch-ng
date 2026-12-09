#include "aac_enc.h"

#include <fdk-aac/aacenc_lib.h>
#include <stdlib.h>
#include <string.h>

struct aac_enc {
  HANDLE_AACENCODER h;
  AACENC_InfoStruct info;
  INT_PCM pcm16[AAC_FRAME_SAMPLES * 2];
};

aac_enc_t *aac_enc_open(uint32_t bitrate) {
  aac_enc_t *e = calloc(1, sizeof *e);
  if (!e) return NULL;
  if (aacEncOpen(&e->h, 0, 2) != AACENC_OK) goto fail;
  if (aacEncoder_SetParam(e->h, AACENC_AOT, AOT_AAC_LC) != AACENC_OK ||
      aacEncoder_SetParam(e->h, AACENC_SAMPLERATE, 48000) != AACENC_OK ||
      aacEncoder_SetParam(e->h, AACENC_CHANNELMODE, MODE_2) != AACENC_OK ||
      aacEncoder_SetParam(e->h, AACENC_CHANNELORDER, 1) != AACENC_OK ||
      aacEncoder_SetParam(e->h, AACENC_BITRATE, bitrate) != AACENC_OK ||
      aacEncoder_SetParam(e->h, AACENC_TRANSMUX, TT_MP4_RAW) != AACENC_OK ||
      aacEncoder_SetParam(e->h, AACENC_AFTERBURNER, 1) != AACENC_OK)
    goto fail;
  if (aacEncEncode(e->h, NULL, NULL, NULL, NULL) != AACENC_OK) goto fail;
  if (aacEncInfo(e->h, &e->info) != AACENC_OK) goto fail;
  if (e->info.frameLength != AAC_FRAME_SAMPLES) goto fail;
  return e;
fail:
  aac_enc_close(e);
  return NULL;
}

void aac_enc_close(aac_enc_t *e) {
  if (!e) return;
  if (e->h) aacEncClose(&e->h);
  free(e);
}

size_t aac_enc_asc(aac_enc_t *e, uint8_t *out, size_t cap) {
  size_t n = e->info.confSize;
  if (n > cap) return 0;
  memcpy(out, e->info.confBuf, n);
  return n;
}

uint32_t aac_enc_delay(aac_enc_t *e) { return e->info.nDelay; }

int aac_enc_encode(aac_enc_t *e, const float *pcm, uint8_t *out, size_t cap) {
  for (int i = 0; i < AAC_FRAME_SAMPLES * 2; i++) {
    float v = pcm ? pcm[i] * 32768.0f : 0.0f;
    if (v > 32767.0f) v = 32767.0f;
    if (v < -32768.0f) v = -32768.0f;
    e->pcm16[i] = (INT_PCM)v;
  }

  void *in_ptr = e->pcm16, *out_ptr = out;
  INT in_id = IN_AUDIO_DATA, in_size = (INT)sizeof e->pcm16, in_el = (INT)sizeof(INT_PCM);
  INT out_id = OUT_BITSTREAM_DATA, out_size = (INT)cap, out_el = 1;
  AACENC_BufDesc in_buf = {1, &in_ptr, &in_id, &in_size, &in_el};
  AACENC_BufDesc out_buf = {1, &out_ptr, &out_id, &out_size, &out_el};
  AACENC_InArgs in_args = {AAC_FRAME_SAMPLES * 2, 0};
  AACENC_OutArgs out_args;
  memset(&out_args, 0, sizeof out_args);

  if (aacEncEncode(e->h, &in_buf, &out_buf, &in_args, &out_args) != AACENC_OK) return -1;
  return out_args.numOutBytes;
}
